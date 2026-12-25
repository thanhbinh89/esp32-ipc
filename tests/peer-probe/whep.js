/*
 * Watch what the camera publishes to a WHIP server, from the viewer's side.
 *
 * probe.js talks to the camera itself and gets no answer from one that publishes: that
 * is what this is for. It plays the stream back over WHEP and counts what arrives.
 *
 * "late" are packets that got lost on the way from the camera and arrived after it sent
 * them again; "lost" never came.
 *
 * Usage: WHIP_URL='https://...' node whep.js [seconds]
 *        with the URL the camera has in CONFIG_APP_WHIP_URL (SRS keeps /whep/ next to /whip/)
 */

const { RTCPeerConnection, RTCRtpCodecParameters } = require('werift');

const url = new URL(process.env.WHIP_URL || '');
const runSeconds = Number(process.argv[2] || 30);
url.pathname = url.pathname.replace('/whip/', '/whep/');

const codecs = {
  video: [
    new RTCRtpCodecParameters({
      mimeType: 'video/H264',
      clockRate: 90000,
      payloadType: 102,
      rtcpFeedback: [{ type: 'nack' }, { type: 'nack', parameter: 'pli' }],
      parameters: 'level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
    }),
  ],
  audio: [
    new RTCRtpCodecParameters({ mimeType: 'audio/PCMA', clockRate: 8000, channels: 1, payloadType: 8 }),
  ],
};

/* Per track: missing sequence numbers with the time each gap was noticed. */
const newTrack = () => ({ packets: 0, bytes: 0, frames: 0, last: null, missing: new Map(), late: [] });
const tracks = { video: newTrack(), audio: newTrack() };

function onRtp(t, { header, payload }) {
  t.packets++;
  t.bytes += payload.length;
  if (header.marker) t.frames++;

  const seq = header.sequenceNumber;
  const step = t.last === null ? 1 : (seq - t.last) & 0xffff;
  if (step > 0 && step < 0x8000) {
    for (let i = 1; i < step; i++) t.missing.set((t.last + i) & 0xffff, Date.now());
    t.last = seq;
  } else if (t.missing.has(seq)) {
    t.late.push(Date.now() - t.missing.get(seq));
    t.missing.delete(seq);
  }
}

async function main() {
  const pc = new RTCPeerConnection({ iceServers: [], codecs });
  for (const kind of ['audio', 'video']) {
    pc.addTransceiver(kind, { direction: 'recvonly' }).onTrack.subscribe((track) =>
      track.onReceiveRtp.subscribe((rtp) => onRtp(tracks[kind], rtp))
    );
  }

  await pc.setLocalDescription(await pc.createOffer());
  const res = await fetch(url, {
    method: 'POST',
    headers: { 'content-type': 'application/sdp' },
    body: pc.localDescription.sdp,
  });
  const answer = await res.text();
  if (res.status !== 201) throw new Error(`server refused: HTTP ${res.status} ${answer.slice(0, 120)}`);
  await pc.setRemoteDescription({ type: 'answer', sdp: answer });

  let before = { frames: 0, bytes: 0, packets: 0 };
  const ticker = setInterval(() => {
    const { video, audio } = tracks;
    const kbps = Math.round(((video.bytes - before.bytes) * 8) / 1000);
    console.log(`fps=${video.frames - before.frames} kbps=${kbps} lost=${video.missing.size} audio=${audio.packets - before.packets}/50`);
    before = { frames: video.frames, bytes: video.bytes, packets: audio.packets };
  }, 1000);

  await new Promise((resolve) => setTimeout(resolve, runSeconds * 1000));
  clearInterval(ticker);

  for (const [kind, t] of Object.entries(tracks)) {
    const late = t.late.sort((a, b) => a - b);
    const rate = (kind === 'video' ? t.frames : t.packets) / runSeconds;
    console.log(
      `${kind}: ${rate.toFixed(1)} ${kind === 'video' ? 'fps' : 'packets/s of 50'}, ${t.packets} packets, ` +
        `${t.missing.size} lost, ${late.length} late` + (late.length ? ` (median ${late[late.length >> 1]} ms)` : '')
    );
  }

  const session = res.headers.get('location');
  if (session) await fetch(new URL(session, url), { method: 'DELETE' });
}

main().then(
  () => process.exit(0),
  (err) => {
    console.error(err.message);
    process.exit(1);
  }
);
