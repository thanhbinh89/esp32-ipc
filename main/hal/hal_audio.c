#include "hal_audio.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_codec_dev_defaults.h"

#include "app_config.h"

#define APP_AUDIO_I2C_NUM         CONFIG_APP_AUDIO_I2C_NUM
#define APP_AUDIO_I2S_NUM         CONFIG_APP_AUDIO_I2S_NUM
#define APP_AUDIO_I2C_SCL_IO      CONFIG_APP_AUDIO_I2C_SCL_IO
#define APP_AUDIO_I2C_SDA_IO      CONFIG_APP_AUDIO_I2C_SDA_IO
#define APP_AUDIO_I2S_MCK_IO      CONFIG_APP_AUDIO_I2S_MCK_IO
#define APP_AUDIO_I2S_BCK_IO      CONFIG_APP_AUDIO_I2S_BCK_IO
#define APP_AUDIO_I2S_WS_IO       CONFIG_APP_AUDIO_I2S_WS_IO
#define APP_AUDIO_I2S_DO_IO       CONFIG_APP_AUDIO_I2S_DO_IO
#define APP_AUDIO_I2S_DI_IO       CONFIG_APP_AUDIO_I2S_DI_IO
#define APP_AUDIO_PA_IO           CONFIG_APP_AUDIO_PA_IO
#define APP_AUDIO_SAMPLE_RATE     CONFIG_APP_AUDIO_SAMPLE_RATE
#define APP_AUDIO_MCLK_MULTIPLE   CONFIG_APP_AUDIO_MCLK_MULTIPLE
#define APP_AUDIO_VOLUME          CONFIG_APP_AUDIO_VOLUME
#define APP_AUDIO_MIC_GAIN        CONFIG_APP_AUDIO_MIC_GAIN

static const char *TAG = "hal_audio";

static esp_codec_dev_handle_t s_codec;
static const audio_codec_data_if_t *s_i2s_data_if;
static i2s_chan_handle_t s_tx_handle;
static i2s_chan_handle_t s_rx_handle;

static esp_err_t audio_i2s_init(void) {
    if (s_i2s_data_if) {
        return ESP_OK;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(APP_AUDIO_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = AUDIO_DMA_BLOCKS;
    chan_cfg.dma_frame_num = AUDIO_BLOCK_SAMPLES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_handle, &s_rx_handle), TAG, "new i2s channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(APP_AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = APP_AUDIO_I2S_MCK_IO,
            .bclk = APP_AUDIO_I2S_BCK_IO,
            .ws = APP_AUDIO_I2S_WS_IO,
            .dout = APP_AUDIO_I2S_DO_IO,
            .din = APP_AUDIO_I2S_DI_IO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = APP_AUDIO_MCLK_MULTIPLE;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_handle, &std_cfg), TAG, "init i2s tx failed");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_handle, &std_cfg), TAG, "init i2s rx failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_handle), TAG, "enable i2s tx failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_handle), TAG, "enable i2s rx failed");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = APP_AUDIO_I2S_NUM,
        .rx_handle = s_rx_handle,
        .tx_handle = s_tx_handle,
    };
    s_i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(s_i2s_data_if, ESP_FAIL, TAG, "new i2s data interface failed");

    return ESP_OK;
}

esp_err_t hal_audio_init(void) {
    if (s_codec) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t i2c_handle = NULL;
    ESP_RETURN_ON_ERROR(i2c_master_get_bus_handle(APP_AUDIO_I2C_NUM, &i2c_handle), TAG, "get shared i2c bus failed");
    ESP_RETURN_ON_ERROR(audio_i2s_init(), TAG, "audio i2s init failed");

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(gpio_if, ESP_FAIL, TAG, "new gpio interface failed");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = APP_AUDIO_I2C_NUM,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_handle,
    };
    const audio_codec_ctrl_if_t *i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(i2c_ctrl_if, ESP_FAIL, TAG, "new i2c ctrl interface failed");

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0,
        .codec_dac_voltage = 3.3,
    };
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = i2c_ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = APP_AUDIO_PA_IO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
        .no_dac_ref = false,    /* right channel: what the DAC plays, for the echo canceller */
        .mclk_div = APP_AUDIO_MCLK_MULTIPLE,
    };
    const audio_codec_if_t *es8311_dev = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(es8311_dev, ESP_FAIL, TAG, "new es8311 codec failed");

    esp_codec_dev_cfg_t codec_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = es8311_dev,
        .data_if = s_i2s_data_if,
    };
    s_codec = esp_codec_dev_new(&codec_dev_cfg);
    ESP_RETURN_ON_FALSE(s_codec, ESP_FAIL, TAG, "new codec dev failed");

    esp_codec_dev_sample_info_t sample_info = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 0,
        .sample_rate = APP_AUDIO_SAMPLE_RATE,
        .mclk_multiple = APP_AUDIO_MCLK_MULTIPLE,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_codec, &sample_info) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "open codec failed");
    ESP_RETURN_ON_FALSE(esp_codec_dev_set_out_vol(s_codec, APP_AUDIO_VOLUME) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "set volume failed");
    ESP_RETURN_ON_FALSE(esp_codec_dev_set_in_gain(s_codec, APP_AUDIO_MIC_GAIN) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "set mic gain failed");

    ESP_LOGI(TAG, "ES8311 ready: i2c=%d scl=%d sda=%d i2s=%d sample_rate=%d", APP_AUDIO_I2C_NUM,
             APP_AUDIO_I2C_SCL_IO, APP_AUDIO_I2C_SDA_IO, APP_AUDIO_I2S_NUM, APP_AUDIO_SAMPLE_RATE);
    return ESP_OK;
}

esp_codec_dev_handle_t hal_audio_get_handle(void) {
    return s_codec;
}
