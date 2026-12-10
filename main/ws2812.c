// Minimal WS2812B driver on the RMT peripheral (no extra components needed).
#include <stdlib.h>
#include <string.h>
#include "ws2812.h"
#include "driver/rmt_tx.h"

#define RMT_RES_HZ 10000000   // 10 MHz -> 0.1 us per tick

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;
static uint8_t *s_buf;        // GRB bytes
static int s_count;

esp_err_t ws2812_init(int gpio, int count)
{
    s_count = count;
    s_buf = calloc(count * 3, 1);
    if (!s_buf) return ESP_ERR_NO_MEM;
    rmt_tx_channel_config_t cc = {
        .gpio_num = gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RES_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&cc, &s_chan));
    rmt_bytes_encoder_config_t ec = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},   // 0.3 us high, 0.9 us low
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},   // 0.9 us high, 0.3 us low
        .flags.msb_first = 1,
    };
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&ec, &s_enc));
    return rmt_enable(s_chan);
}

void ws2812_set(int i, uint8_t r, uint8_t g, uint8_t b)
{
    if (i < 0 || i >= s_count) return;
    s_buf[i * 3] = g; s_buf[i * 3 + 1] = r; s_buf[i * 3 + 2] = b;
}

void ws2812_clear(void) { memset(s_buf, 0, s_count * 3); }

esp_err_t ws2812_show(void)
{
    rmt_transmit_config_t tc = {.loop_count = 0};
    esp_err_t e = rmt_transmit(s_chan, s_enc, s_buf, s_count * 3, &tc);
    if (e == ESP_OK) e = rmt_tx_wait_all_done(s_chan, 50);
    return e;   // the 20 ms frame period gives the >50 us reset gap
}
