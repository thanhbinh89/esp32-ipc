#!/usr/bin/env python3
"""Generate imx219.json, the image tuning esp_video applies to this sensor.

usage: make_tuning.py SC2336_JSON LIBCAMERA_JSON > imx219.json

SC2336_JSON     managed_components/espressif__esp_cam_sensor/sensors/sc2336/cfg/sc2336_default_p4_eco4.json
LIBCAMERA_JSON  https://github.com/raspberrypi/libcamera/blob/main/src/ipa/rpi/vc4/data/imx219.json

Exposure control, gamma, sharpening and noise filters are Espressif's, for the same chip
revision. White balance, colour matrix and lens shading are what Raspberry Pi measured on
this camera module.
"""
import json
import sys

# White balance is done in two steps. On a P4 before revision 3 esp_video multiplies the
# automatic one into the colour matrix, and nothing after that clips a burnt-out lamp back
# to white: its green ends up far below red and blue, and it turns pink. So a fixed part
# goes ahead of the matrix, into the lens shading table, where every channel stops at full
# scale. MATRIX_GAIN covers what the automatic part still has to add: with these values
# lamps from 3500 to 5000 K come out white, and nearly so from 3000 to 6500 K.
EARLY_RED = 1.25
EARLY_BLUE = 1.55
MATRIX_GAIN = 1.15

# The 1.12 um pixels here fill up with about a third of the light the 2.7 um ones of the
# SC2336 hold, so the picture is as noisy as the SC2336's at three times the gain.
NOISIER = 3

# Part of the array that is read out, and the size of all of it
WIDTH, HEIGHT = 1920, 1080
ARRAY_WIDTH, ARRAY_HEIGHT = 3280, 2464
# Raspberry Pi's shading tables cover all of it with this many cells
CELLS_X, CELLS_Y = 16, 12


def sample(table, x, y):
    """A shading table at pixel (x, y) of our picture, which is the middle of the array
    turned by 180 degrees."""
    cx = ((ARRAY_WIDTH + WIDTH) / 2 - 1 - x) / ARRAY_WIDTH * CELLS_X - 0.5
    cy = ((ARRAY_HEIGHT + HEIGHT) / 2 - 1 - y) / ARRAY_HEIGHT * CELLS_Y - 0.5
    i, j = int(cx), int(cy)
    fx, fy = cx - i, cy - j
    top, bottom = ((1 - fx) * table[row * CELLS_X + i] + fx * table[row * CELLS_X + i + 1] for row in (j, j + 1))
    return (1 - fy) * top + fy * bottom


def isp_grid(gain):
    """The ISP interpolates between gains 64 pixels apart, starting in the corner."""
    return [round(gain(64 * x, 64 * y), 3)
            for y in range((HEIGHT - 1) // 64 + 2)
            for x in range((WIDTH - 1) // 64 + 2)]


def dump(node, depth=0):
    outer, inner = "    " * depth, "    " * (depth + 1)
    if isinstance(node, dict):
        return "{\n" + ",\n".join(f"{inner}{json.dumps(k)}: {dump(v, depth + 1)}" for k, v in node.items()) + f"\n{outer}}}"
    if isinstance(node, list) and node and isinstance(node[0], (int, float)):
        n = {9: 3, 25: 5, 558: 31}.get(len(node), len(node))
        rows = (", ".join(json.dumps(x) for x in node[i:i + n]) for i in range(0, len(node), n))
        return "[\n" + ",\n".join(inner + row for row in rows) + f"\n{outer}]"
    if isinstance(node, list):
        return "[\n" + ",\n".join(inner + dump(v, depth + 1) for v in node) + f"\n{outer}]"
    return json.dumps(node)


tuning = json.load(open(sys.argv[1]))["SC2336"]
rpi = {name: a for entry in json.load(open(sys.argv[2]))["algorithms"] for name, a in entry.items()}

# What grey looks like, green being 1, from 2500 K to 8600 K; 8 % to spare on either side
curve = rpi["rpi.awb"]["ct_curve"]
for name, early, ratios in (("rg", EARLY_RED, curve[1::3]), ("bg", EARLY_BLUE, curve[2::3])):
    tuning["awb"]["range"][name] = {"max": round(max(ratios) * early * 1.08, 2),
                                    "min": round(min(ratios) * early * 0.92, 2)}

# The daylight matrix at half strength. In full it would amplify noise 1.5 times as much and
# bring some of the pink back.
measured = next(c["ccm"] for c in rpi["rpi.ccm"]["ccms"] if c["ct"] == 4650)
identity = [1, 0, 0, 0, 1, 0, 0, 0, 1]
matrix = [round(MATRIX_GAIN * (one + 0.5 * (m - one)), 3) for m, one in zip(measured, identity)]
for row in range(3):  # rounding must not tint grey
    matrix[4 * row] = round(matrix[4 * row] + MATRIX_GAIN - sum(matrix[3 * row:3 * row + 3]), 3)
tuning["acc"]["ccm"]["table"] = [{"color_temp": 0, "matrix": matrix}]
tuning["acc"]["ccm"]["low_luma"]["matrix"] = [MATRIX_GAIN * one for one in identity]

shading = rpi["rpi.alsc"]


def brightness(x, y):
    return 1 + shading["luminance_strength"] * (sample(shading["luminance_lut"], x, y) - 1)


def colour(name):
    """How a colour falls off towards the edges, relative to the middle of the picture."""
    tables = [c["table"] for c in shading[name] if c["ct"] in (3850, 6000)]
    return lambda x, y: sum(sample(t, x, y) / sample(t, WIDTH / 2, HEIGHT / 2) for t in tables) / len(tables)


red, blue = colour("calibrations_Cr"), colour("calibrations_Cb")
green_grid = isp_grid(brightness)
tuning["acc"]["lsc"] = {
    "model": 0, "img_w": WIDTH, "img_h": HEIGHT, "lsc_tbl_size": len(green_grid),
    "table": [{
        "ct": 4650,
        "calibrations_r_tbl": isp_grid(lambda x, y: EARLY_RED * brightness(x, y) * red(x, y)),
        "calibrations_gr_tbl": green_grid,
        "calibrations_gb_tbl": green_grid,
        "calibrations_b_tbl": isp_grid(lambda x, y: EARLY_BLUE * brightness(x, y) * blue(x, y)),
    }],
}

for by_gain in (tuning["adn"]["bf"], tuning["adn"]["demosaic"], tuning["aen"]["sharpen"], tuning["aen"]["contrast"]):
    for entry in by_gain:
        entry["gain"] = max(1, round(entry["gain"] / NOISIER, 1))

print(dump({"version": 1, "IMX219": tuning}))
