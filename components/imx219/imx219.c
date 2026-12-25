/*
 * Sony IMX219, the sensor of the Raspberry Pi Camera V2, for esp_cam_sensor / esp_video.
 *
 * One mode: 1920x1080 RAW10 at 30 fps over two MIPI lanes, cropped from the centre of
 * the 3280x2464 array. Section numbers refer to Sony's IMX219PQH5-C datasheet 7.0.0.
 *
 * The sensor has no auto exposure of its own. esp_video's ISP controller measures every
 * frame and sets exposure and gain through this driver; its tuning is in imx219.json.
 */
#include <math.h>
#include <stdlib.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_cam_sensor.h"
#include "esp_cam_sensor_detect.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "imx219";

#define IMX219_NAME       "IMX219" /* imx219.json is looked up by this name */
#define IMX219_SCCB_ADDR  0x10
#define IMX219_CHIP_ID    0x0219

#define REG_CHIP_ID       0x0000
#define REG_STREAMING     0x0100
#define REG_SOFT_RESET    0x0103
#define REG_GAIN_EXPOSURE 0x0157 /* analog gain, digital gain (2 bytes), exposure (2 bytes) */

#define WIDTH             1920
#define HEIGHT            1080
#define X_START           ((3280 - WIDTH) / 2) /* even, so the colour pattern keeps its phase */
#define Y_START           ((2464 - HEIGHT) / 2)

/*
 * Unbinned, two lanes only keep up with the pixel clock at their full 912 Mbps (9-1), so
 * neither can be lowered, and the pixels of a line arrive at 182 million per second. The
 * ISP only copes with that from 160 MHz up: see patches/espressif__esp_video.patch.
 */
#define PIXEL_CLOCK_HZ    182400000
#define LANE_BPS          912000000
#define LINE_LENGTH       3448 /* clocks, the shortest there is */
#define FRAME_LENGTH      1763 /* lines, for 30 fps */
#define LINE_TIME_NS      ((uint32_t)(LINE_LENGTH * 1000000000ULL / PIXEL_CLOCK_HZ))

#define EXPOSURE_MIN      4
#define EXPOSURE_MAX      (FRAME_LENGTH - 4) /* 5-7 */
#define EXPOSURE_DEFAULT  (FRAME_LENGTH / 2)

/*
 * The sensor adds 64 to every 10-bit pixel. That has to go before white balance, which
 * would otherwise multiply it differently per channel and tint the shadows, and the ISP
 * of a P4 before revision 3 cannot subtract. So ask for less of it; a little must stay
 * or noise around black gets clipped on one side.
 */
#define BLACK_LEVEL       8

/* Total gain in steps of 3 %, 1x to 42.7x: analog up to its limit of 10.7x, digital beyond. */
#define GAIN_STEPS        128
#define GAIN_RATIO        1.03f
#define ANALOG_CODE_MAX   232
static uint32_t s_gain_x1000[GAIN_STEPS];

struct imx219 {
    esp_cam_sensor_device_t dev; /* first, so that a dev pointer is also ours */
    uint32_t exposure;           /* lines */
    uint32_t gain;               /* index into s_gain_x1000 */
};

static const struct {
    uint16_t reg;
    uint16_t val;
    uint8_t bytes;
} s_mode_regs[] = {
    /* Unlock 0x3000-0x5fff, then settings Sony does not document. Every driver for this
     * sensor writes them, Linux included. */
    {0x30eb, 0x05, 1}, {0x30eb, 0x0c, 1}, {0x300a, 0xff, 1},
    {0x300b, 0xff, 1}, {0x30eb, 0x05, 1}, {0x30eb, 0x09, 1},
    {0x455e, 0x00, 1}, {0x471e, 0x4b, 1}, {0x4767, 0x0f, 1}, {0x4750, 0x14, 1},
    {0x4540, 0x00, 1}, {0x47b4, 0x14, 1}, {0x4713, 0x30, 1}, {0x478b, 0x10, 1},
    {0x478f, 0x10, 1}, {0x4793, 0x10, 1}, {0x4797, 0x0e, 1}, {0x479b, 0x0e, 1},

    /* The module's 24 MHz oscillator / 3, x57 / 5 for the pixels, x114 for the lanes */
    {0x0301, 5, 1}, {0x0303, 1, 1}, {0x0304, 3, 1}, {0x0305, 3, 1},
    {0x0306, 57, 2}, {0x0309, 10, 1}, {0x030b, 1, 1}, {0x030c, 114, 2},

    {0x0114, 1, 1},       /* two lanes */
    {0x0128, 0, 1},       /* MIPI timing worked out by the sensor... */
    {0x012a, 24 << 8, 2}, /* ...from its input clock in MHz */
    {0x018c, 0x0a0a, 2},  /* RAW10 */

    {0x0160, FRAME_LENGTH, 2}, {0x0162, LINE_LENGTH, 2},
    {0x0164, X_START, 2}, {0x0166, X_START + WIDTH - 1, 2},
    {0x0168, Y_START, 2}, {0x016a, Y_START + HEIGHT - 1, 2},
    {0x016c, WIDTH, 2}, {0x016e, HEIGHT, 2},
    {0x0170, 1, 1}, {0x0171, 1, 1}, /* no subsampling */
    {0x0174, 0, 1}, {0x0175, 0, 1}, /* no binning */
    {0x0172, 3, 1},                 /* mirrored and flipped: upright with the cable at the bottom */

    {0xd1ea, BLACK_LEVEL, 2},
};

static const esp_cam_sensor_isp_info_t s_isp_info = {
    .isp_v1_info = {
        .version = SENSOR_ISP_INFO_VERSION_DEFAULT,
        .pclk = PIXEL_CLOCK_HZ,
        .hts = LINE_LENGTH,
        .vts = FRAME_LENGTH,
        .tline_ns = LINE_TIME_NS,
        .exp_def = EXPOSURE_DEFAULT,
        .gain_def = 0,
        .bayer_type = ESP_CAM_SENSOR_BAYER_BGGR, /* RGGB, turned by the flip above */
    },
};

static const esp_cam_sensor_format_t s_format = {
    .name = "MIPI_2lane_24Minput_RAW10_1920x1080_30fps",
    .format = ESP_CAM_SENSOR_PIXFORMAT_RAW10,
    .port = ESP_CAM_SENSOR_MIPI_CSI,
    .xclk = 24000000,
    .width = WIDTH,
    .height = HEIGHT,
    .fps = 30,
    .isp_info = &s_isp_info,
    .mipi_info = {
        .mipi_clk = LANE_BPS,
        .lane_num = 2,
        .line_sync_en = false,
    },
};

/* One I2C write for both, so that they reach the sensor in the same frame. */
static esp_err_t set_exposure_and_gain(struct imx219 *cam, uint32_t lines, uint32_t gain) {
    lines = MIN(MAX(lines, EXPOSURE_MIN), EXPOSURE_MAX);
    gain = MIN(gain, GAIN_STEPS - 1);

    /* Analog gain is 256 / (256 - code). Round it down and let digital make up the rest. */
    const float total = s_gain_x1000[gain] / 1000.0f;
    const int code = MIN((int)(256 - 256 / total), ANALOG_CODE_MAX);
    const int digital = lroundf(total * (256 - code)); /* 256 is 1x */

    const uint8_t regs[] = {code, digital >> 8, digital, lines >> 8, lines};
    ESP_RETURN_ON_ERROR(esp_sccb_transmit_reg_a16(cam->dev.sccb_handle, REG_GAIN_EXPOSURE, regs, sizeof(regs)),
                        TAG, "exposure write failed");
    cam->exposure = lines;
    cam->gain = gain;
    return ESP_OK;
}

static int imx219_query_para_desc(esp_cam_sensor_device_t *dev, esp_cam_sensor_param_desc_t *qdesc) {
    switch (qdesc->id) {
    case ESP_CAM_SENSOR_EXPOSURE_VAL:
        qdesc->type = ESP_CAM_SENSOR_PARAM_TYPE_NUMBER;
        qdesc->number.minimum = EXPOSURE_MIN;
        qdesc->number.maximum = EXPOSURE_MAX;
        qdesc->number.step = 1;
        qdesc->default_value = EXPOSURE_DEFAULT;
        return ESP_OK;
    case ESP_CAM_SENSOR_GAIN:
        qdesc->type = ESP_CAM_SENSOR_PARAM_TYPE_ENUMERATION;
        qdesc->enumeration.count = GAIN_STEPS;
        qdesc->enumeration.elements = s_gain_x1000;
        qdesc->default_value = 0;
        return ESP_OK;
    case ESP_CAM_SENSOR_GROUP_EXP_GAIN:
        qdesc->type = ESP_CAM_SENSOR_PARAM_TYPE_U8;
        qdesc->u8.size = sizeof(esp_cam_sensor_gh_exp_gain_t);
        return ESP_OK;
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

static int imx219_get_para_value(esp_cam_sensor_device_t *dev, uint32_t id, void *arg, size_t size) {
    const struct imx219 *cam = (const struct imx219 *)dev;

    switch (id) {
    case ESP_CAM_SENSOR_EXPOSURE_VAL:
        *(uint32_t *)arg = cam->exposure;
        return ESP_OK;
    case ESP_CAM_SENSOR_GAIN:
        *(uint32_t *)arg = cam->gain;
        return ESP_OK;
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

static int imx219_set_para_value(esp_cam_sensor_device_t *dev, uint32_t id, const void *arg, size_t size) {
    struct imx219 *cam = (struct imx219 *)dev;

    switch (id) {
    case ESP_CAM_SENSOR_EXPOSURE_VAL:
        return set_exposure_and_gain(cam, *(const uint32_t *)arg, cam->gain);
    case ESP_CAM_SENSOR_GAIN:
        return set_exposure_and_gain(cam, cam->exposure, *(const uint32_t *)arg);
    case ESP_CAM_SENSOR_GROUP_EXP_GAIN: {
        const esp_cam_sensor_gh_exp_gain_t *group = (const esp_cam_sensor_gh_exp_gain_t *)arg;
        const uint32_t lines = group->exposure_val ? group->exposure_val
                                                   : group->exposure_us * 1000ULL / LINE_TIME_NS;
        return set_exposure_and_gain(cam, lines, group->gain_index);
    }
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

static int imx219_query_support_formats(esp_cam_sensor_device_t *dev, esp_cam_sensor_format_array_t *formats) {
    formats->count = 1;
    formats->format_array = &s_format;
    return ESP_OK;
}

static int imx219_query_support_capability(esp_cam_sensor_device_t *dev, esp_cam_sensor_capability_t *cap) {
    cap->fmt_raw = 1;
    return ESP_OK;
}

static int imx219_set_format(esp_cam_sensor_device_t *dev, const esp_cam_sensor_format_t *format) {
    /* The sensor runs from its own power and clock: after a reset of the P4 alone it is
     * still streaming the old settings. */
    ESP_RETURN_ON_ERROR(esp_sccb_transmit_reg_a16v8(dev->sccb_handle, REG_SOFT_RESET, 1), TAG, "reset failed");
    vTaskDelay(pdMS_TO_TICKS(10));

    for (size_t i = 0; i < ARRAY_SIZE(s_mode_regs); i++) {
        const uint16_t reg = s_mode_regs[i].reg, val = s_mode_regs[i].val;
        ESP_RETURN_ON_ERROR(s_mode_regs[i].bytes == 2 ? esp_sccb_transmit_reg_a16v16(dev->sccb_handle, reg, val)
                                                      : esp_sccb_transmit_reg_a16v8(dev->sccb_handle, reg, val),
                            TAG, "write to 0x%04x failed", reg);
    }

    return set_exposure_and_gain((struct imx219 *)dev, EXPOSURE_DEFAULT, 0);
}

static int imx219_get_format(esp_cam_sensor_device_t *dev, esp_cam_sensor_format_t *format) {
    *format = s_format;
    return ESP_OK;
}

static int imx219_priv_ioctl(esp_cam_sensor_device_t *dev, uint32_t cmd, void *arg) {
    if (cmd != ESP_CAM_SENSOR_IOC_S_STREAM) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    dev->stream_status = *(const int *)arg != 0;
    return esp_sccb_transmit_reg_a16v8(dev->sccb_handle, REG_STREAMING, dev->stream_status);
}

static int imx219_del(esp_cam_sensor_device_t *dev) {
    free(dev);
    return ESP_OK;
}

static const esp_cam_sensor_ops_t s_ops = {
    .query_para_desc = imx219_query_para_desc,
    .get_para_value = imx219_get_para_value,
    .set_para_value = imx219_set_para_value,
    .query_support_formats = imx219_query_support_formats,
    .query_support_capability = imx219_query_support_capability,
    .set_format = imx219_set_format,
    .get_format = imx219_get_format,
    .priv_ioctl = imx219_priv_ioctl,
    .del = imx219_del,
};

/* esp_video_init() calls this through the linker section it is registered in below. */
esp_cam_sensor_device_t *imx219_detect(esp_cam_sensor_config_t *config) {
    uint16_t id;
    if (esp_sccb_transmit_receive_reg_a16v16(config->sccb_handle, REG_CHIP_ID, &id) != ESP_OK ||
        id != IMX219_CHIP_ID) {
        return NULL; /* esp_video says so in the log */
    }

    struct imx219 *cam = calloc(1, sizeof(*cam));
    if (!cam) {
        return NULL;
    }

    for (int i = 0; i < GAIN_STEPS; i++) {
        s_gain_x1000[i] = lroundf(1000 * powf(GAIN_RATIO, i));
    }

    cam->dev = (esp_cam_sensor_device_t) {
        .name = IMX219_NAME,
        .sccb_handle = config->sccb_handle,
        .xclk_pin = config->xclk_pin,
        .reset_pin = config->reset_pin,
        .pwdn_pin = config->pwdn_pin,
        .sensor_port = ESP_CAM_SENSOR_MIPI_CSI,
        .cur_format = &s_format,
        .id.pid = id,
        .ops = &s_ops,
    };
    ESP_LOGI(TAG, "detected, chip id 0x%04x", id);
    return &cam->dev;
}

ESP_CAM_SENSOR_DETECT_FN(imx219_detect, ESP_CAM_SENSOR_MIPI_CSI, IMX219_SCCB_ADDR) {
    return imx219_detect(config);
}
