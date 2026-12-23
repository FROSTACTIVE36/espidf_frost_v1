#include "display.hpp"
#include "frost_tune.hpp"
#include "reminder_types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "LovyanGFX.hpp"
#include "qrcode.h"

#include "display_assets.hpp"   // home_bg, home icons, clock_bg, frost_logo, hydration_consumption (zlib, PSRAM)
#include "images/home_font_time.h"
#include "images/home_font_clock.h"
#include "images/home_font_pill.h"
#include "images/home_font_title.h"
#include "reminder_engine.hpp"
#include "images/font.h"
#include "images/font_regular.h"
#include "images/font_small.h"
#include "action_log.hpp"
#include "consumption_tracker.hpp"
#include "scale.hpp"
#include "images/drinkwater1.h"
#include "images/image_time_to_stretch_inverted.h"
#include "images/rule.h"
#include "images/short_walk.h"
#include "images/medication_background.h"
#include "images/meditation.h"
#include "images/bottle_clean.h"
#include "aura_face.hpp"
#include "display_mirror.hpp"
#include "frost_errors.hpp"
#include "configuration_storage.hpp"
#include "onboarding.hpp"


static const char *TAG = "FROST_DISPLAY";

/* Pixels of a compressed full-screen picture (display_assets.cpp); black if it cannot be inflated. */
template <typename Gfx>
static void push_asset(Gfx& gfx, int32_t x, int32_t y, int32_t w, int32_t h, DisplayAsset asset, size_t offset_px = 0)
{
    const uint16_t* px = display_asset(asset);
    if (px) gfx.pushImage(x, y, w, h, px + offset_px);
    else gfx.fillRect(x, y, w, h, TFT_BLACK);
}

/* =========================================================
 * Display configuration
 * ========================================================= */

#define DISPLAY_WIDTH  240
#define DISPLAY_HEIGHT 240

#define DISPLAY_SCLK_PIN GPIO_NUM_12
#define DISPLAY_MOSI_PIN GPIO_NUM_11
#define DISPLAY_MISO_PIN GPIO_NUM_NC
#define DISPLAY_DC_PIN   GPIO_NUM_13
#define DISPLAY_CS_PIN   GPIO_NUM_10
#define DISPLAY_RST_PIN  GPIO_NUM_4

/* =========================================================
 * Clock layout
 * ========================================================= */

static constexpr int CLOCK_CENTER_X = 120;
static constexpr int CLOCK_CENTER_Y = 120;

static constexpr int CLOCK_PROGRESS_RADIUS = 112;
static constexpr int CLOCK_PROGRESS_WIDTH = 6;

/*
 * Pomodoro progress geometry copied from the working Arduino version.
 */
static constexpr int POMODORO_CENTER_X = 120;
static constexpr int POMODORO_CENTER_Y = 120;
static constexpr int POMODORO_CLOCK_RADIUS = 111;
static constexpr int POMODORO_PROGRESS_RADIUS = POMODORO_CLOCK_RADIUS + 2;
static constexpr int POMODORO_PROGRESS_WIDTH = 7;

static constexpr uint16_t POMODORO_FOCUS_ARC_COLOR = 0x8260;
static constexpr uint16_t POMODORO_BREAK_ARC_COLOR = TFT_GREEN;

/* =========================================================
 * LovyanGFX device
 * ========================================================= */

class LGFX : public lgfx::LGFX_Device
{
private:
    lgfx::Panel_GC9A01 panel_;
    lgfx::Bus_SPI bus_;

public:
    LGFX()
    {
        configure_bus();
        configure_panel();
        setPanel(&panel_);
    }

private:
    void configure_bus()
    {
        auto config = bus_.config();

        config.spi_host = SPI2_HOST;
        config.spi_mode = 0;

        config.freq_write = 40000000;
        config.freq_read = 16000000;

        config.spi_3wire = false;
        config.use_lock = true;
        config.dma_channel = SPI_DMA_CH_AUTO;

        config.pin_sclk = DISPLAY_SCLK_PIN;
        config.pin_mosi = DISPLAY_MOSI_PIN;
        config.pin_miso = DISPLAY_MISO_PIN;
        config.pin_dc = DISPLAY_DC_PIN;

        bus_.config(config);
        panel_.setBus(&bus_);
    }

    void configure_panel()
    {
        auto config = panel_.config();

        config.pin_cs = DISPLAY_CS_PIN;
        config.pin_rst = DISPLAY_RST_PIN;
        config.pin_busy = -1;

        config.memory_width = DISPLAY_WIDTH;
        config.memory_height = DISPLAY_HEIGHT;

        config.panel_width = DISPLAY_WIDTH;
        config.panel_height = DISPLAY_HEIGHT;

        config.offset_x = 0;
        config.offset_y = 0;

        /*
         * This GC9A01 module needs display inversion ON (INVON).
         * With invert=false every colour came out as its negative:
         * navy backgrounds showed white and sky blue showed orange-red.
         * rgb_order=false (BGR MADCTL bit) is correct for this panel.
         */
        config.rgb_order = false;
        config.invert = true;

        config.readable = false;
        config.bus_shared = false;

        panel_.config(config);
    }
};

/* =========================================================
 * Display objects
 * ========================================================= */

static LGFX display;
static LGFX_Sprite screen(&display);

static bool display_ready = false;
static bool sprite_ready = false;

/* =========================================================
 * Full-screen cross-fade support
 * ========================================================= */

static constexpr size_t FRAME_PIXEL_COUNT =
    static_cast<size_t>(DISPLAY_WIDTH) *
    static_cast<size_t>(DISPLAY_HEIGHT);

static constexpr size_t FRAME_BYTES =
    FRAME_PIXEL_COUNT * sizeof(uint16_t);

#define CROSSFADE_STEPS (static_cast<uint8_t>(tune_u(TuneId::DISPLAY_FADE_STEPS)))  /* Macros tab (frost_tune) */
#define CROSSFADE_STEP_DELAY_MS (tune_u(TuneId::DISPLAY_FADE_STEP_MS))

static uint16_t* last_frame_buffer = nullptr;
static uint16_t* blend_frame_buffer = nullptr;
// The screen without the island: the island is drawn on top for the push, then the screen is put back.
static uint16_t* island_base_buffer = nullptr;
static bool island_on_frame = false;      // the last pushed frame showed the island
static uint64_t last_present_ms = 0;
static void draw_action_log_overlay();
static uint16_t* screen_frame_buffer = nullptr;

static bool last_frame_valid = false;
static bool normal_reminder_visible = false;
static bool boot_transition_pending = false;
static bool dnd_indicator_enabled = false;

static inline uint16_t swap_rgb565_bytes(uint16_t pixel)
{
    return static_cast<uint16_t>(
        (pixel >> 8) |
        (pixel << 8)
    );
}

/*
 * The LovyanGFX sprite is filled from RGB565 image arrays while
 * setSwapBytes(true) is enabled.  Therefore the raw 16-bit words in the
 * sprite buffer are byte-swapped relative to logical RGB565.
 *
 * Blending those raw words directly mixes the wrong bit fields and causes
 * the pink/green/cyan corruption visible during the transition.  Convert
 * both pixels to logical RGB565 first, blend the real R/G/B channels, then
 * convert the result back to the sprite-buffer byte order.
 */
static uint16_t blend_rgb565(
    uint16_t from_stored,
    uint16_t to_stored,
    uint8_t alpha
)
{
    const uint16_t from = swap_rgb565_bytes(from_stored);
    const uint16_t to = swap_rgb565_bytes(to_stored);

    const uint32_t inverse = 255U - alpha;

    const uint32_t from_r = (from >> 11) & 0x1FU;
    const uint32_t from_g = (from >> 5) & 0x3FU;
    const uint32_t from_b = from & 0x1FU;

    const uint32_t to_r = (to >> 11) & 0x1FU;
    const uint32_t to_g = (to >> 5) & 0x3FU;
    const uint32_t to_b = to & 0x1FU;

    const uint32_t r =
        (from_r * inverse + to_r * alpha + 127U) / 255U;
    const uint32_t g =
        (from_g * inverse + to_g * alpha + 127U) / 255U;
    const uint32_t b =
        (from_b * inverse + to_b * alpha + 127U) / 255U;

    const uint16_t logical_rgb565 = static_cast<uint16_t>(
        (r << 11) |
        (g << 5) |
        b
    );

    return swap_rgb565_bytes(logical_rgb565);
}

static void remember_current_frame()
{
    if (last_frame_buffer == nullptr || screen_frame_buffer == nullptr)
    {
        return;
    }

    std::memcpy(last_frame_buffer, screen_frame_buffer, FRAME_BYTES);
    last_frame_valid = true;
}

/* Draw the action log island over whatever screen is being pushed. Returns true when it was drawn. */
static bool island_begin()
{
    ActionLogSnapshot snapshot;
    if (!action_log_get_snapshot(snapshot)) return false;
    if (island_base_buffer == nullptr)
    {
        draw_action_log_overlay();   // no spare buffer: drawn into the screen as before, not removed later
        return false;
    }
    std::memcpy(island_base_buffer, screen_frame_buffer, FRAME_BYTES);
    draw_action_log_overlay();
    return true;
}

/* Put the screen back without the island, so screens that redraw only part of the frame keep working. */
static void island_end(bool drawn)
{
    if (drawn) std::memcpy(screen_frame_buffer, island_base_buffer, FRAME_BYTES);
    island_on_frame = drawn;
    last_present_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

static void present_screen_frame(bool animate)
{
    if (!display_ready || !sprite_ready || screen_frame_buffer == nullptr)
    {
        return;
    }

    const bool island_drawn = island_begin();

    const bool can_crossfade =
        animate &&
        last_frame_valid &&
        last_frame_buffer != nullptr &&
        blend_frame_buffer != nullptr;

    if (can_crossfade)
    {
        /*
         * blend_frame_buffer is kept in the same raw byte order as the
         * sprite framebuffer, so it can be pushed without another swap.
         */
        display.setSwapBytes(false);
        display.startWrite();

        for (uint8_t step = 1; step <= CROSSFADE_STEPS; ++step)
        {
            const uint8_t alpha = static_cast<uint8_t>(
                (static_cast<uint32_t>(step) * 255U) / CROSSFADE_STEPS
            );

            for (size_t pixel = 0; pixel < FRAME_PIXEL_COUNT; ++pixel)
            {
                blend_frame_buffer[pixel] = blend_rgb565(
                    last_frame_buffer[pixel],
                    screen_frame_buffer[pixel],
                    alpha
                );
            }

            display.pushImage(
                0,
                0,
                DISPLAY_WIDTH,
                DISPLAY_HEIGHT,
                blend_frame_buffer
            );

            if (step < CROSSFADE_STEPS)
            {
                vTaskDelay(pdMS_TO_TICKS(CROSSFADE_STEP_DELAY_MS));
            }
        }

        display.endWrite();
        display.setSwapBytes(true);
    }
    else
    {
        display.startWrite();
        screen.pushSprite(0, 0);
        display.endWrite();
    }

    remember_current_frame();
    display_mirror_frame_presented();
    island_end(island_drawn);
}

void display_island_tick(bool allowed)
{
    if (!display_ready || !sprite_ready || screen_frame_buffer == nullptr) return;
    ActionLogSnapshot snapshot;
    const bool visible = allowed && action_log_get_snapshot(snapshot);
    if (!visible && !island_on_frame) return;
    if (!allowed)
    {
        // Onboarding: no island; one push of the plain screen if one was showing.
        display.startWrite();
        screen.pushSprite(0, 0);
        display.endWrite();
        island_on_frame = false;
        return;
    }
    // Re-push the current screen about 30 times a second while the island animates, and once after it closes.
    const uint64_t now = static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
    if (now - last_present_ms < 33) return;
    present_screen_frame(false);
}


/* =========================================================
 * Initialize display
 * ========================================================= */

bool display_init()
{
    ESP_LOGI(TAG, "Initializing GC9A01");

    if (!display.init())
    {
        ESP_LOGE(TAG, "Display initialization failed");
        return false;
    }

    display.setRotation(2);
    display.setSwapBytes(true);
    display.fillScreen(TFT_BLACK);

    display_ready = true;

    /*
     * Create a full-screen RGB565 sprite in external PSRAM.
     * Required bytes: 240 x 240 x 2 = 115200 bytes.
     */
    constexpr size_t SPRITE_BYTES =
        static_cast<size_t>(DISPLAY_WIDTH) *
        static_cast<size_t>(DISPLAY_HEIGHT) *
        sizeof(uint16_t);

    const size_t psram_total =
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    const size_t psram_free_before =
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    const size_t psram_largest_before =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    const size_t internal_free_before =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    ESP_LOGI(
        TAG,
        "Memory before sprite: PSRAM total=%u free=%u largest=%u, internal free=%u",
        static_cast<unsigned>(psram_total),
        static_cast<unsigned>(psram_free_before),
        static_cast<unsigned>(psram_largest_before),
        static_cast<unsigned>(internal_free_before)
    );

    if (
        psram_total == 0 ||
        psram_largest_before < SPRITE_BYTES
    )
    {
        ESP_LOGE(
            TAG,
            "PSRAM unavailable or too small for sprite: need=%u bytes",
            static_cast<unsigned>(SPRITE_BYTES)
        );

        ESP_LOGE(
            TAG,
            "Enable ESP PSRAM and make it available to heap_caps/malloc in menuconfig"
        );

        sprite_ready = false;
        return true;
    }

    screen.setColorDepth(16);

    /* Must be called before createSprite(). */
    screen.setPsram(true);
    screen.setSwapBytes(true);

    void* sprite_buffer =
        screen.createSprite(
            DISPLAY_WIDTH,
            DISPLAY_HEIGHT
        );

    if (sprite_buffer == nullptr)
    {
        ESP_LOGE(
            TAG,
            "PSRAM sprite creation failed: need=%u, free=%u, largest=%u",
            static_cast<unsigned>(SPRITE_BYTES),
            static_cast<unsigned>(
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM)
            ),
            static_cast<unsigned>(
                heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)
            )
        );

        sprite_ready = false;
        return true;
    }

    sprite_ready = true;
    display_asset(DisplayAsset::HOME_BG);      // inflate now: the first home frame is not delayed
    display_asset(DisplayAsset::HOME_ICONS);
    screen_frame_buffer = static_cast<uint16_t*>(sprite_buffer);
    display_mirror_attach(screen_frame_buffer, DISPLAY_WIDTH, DISPLAY_HEIGHT);

    last_frame_buffer = static_cast<uint16_t*>(
        heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );

    blend_frame_buffer = static_cast<uint16_t*>(
        heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    island_base_buffer = static_cast<uint16_t*>(
        heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    if (island_base_buffer == nullptr) ESP_LOGW(TAG, "Island buffer unavailable; the island is drawn into the screen");

    if (last_frame_buffer == nullptr || blend_frame_buffer == nullptr)
    {
        ESP_LOGW(
            TAG,
            "Cross-fade buffers unavailable; display will use direct transitions"
        );

        if (last_frame_buffer != nullptr)
        {
            heap_caps_free(last_frame_buffer);
            last_frame_buffer = nullptr;
        }

        if (blend_frame_buffer != nullptr)
        {
            heap_caps_free(blend_frame_buffer);
            blend_frame_buffer = nullptr;
        }
    }
    else
    {
        ESP_LOGI(
            TAG,
            "Cross-fade buffers ready: %u bytes x 2 in PSRAM",
            static_cast<unsigned>(FRAME_BYTES)
        );
    }

    ESP_LOGI(
        TAG,
        "Display sprite created with PSRAM enabled: buffer=%p, PSRAM free after=%u",
        sprite_buffer,
        static_cast<unsigned>(
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM)
        )
    );

    ESP_LOGI(TAG, "Display and sprite initialized");

    return true;
}

/* =========================================================
 * Clear display
 * ========================================================= */

void display_clear(uint16_t color)
{
    if (!display_ready)
    {
        return;
    }

    display.fillScreen(color);
}

void display_show_service_error(uint8_t error_number)
{
    if (!display_ready || !sprite_ready) return;

    /* STOP error: red ring, code, what failed, what to do (frost_errors catalogue). */
    const ErrInfo* info = errors_info(error_number);
    char code[8] = {};
    std::snprintf(code, sizeof(code), "E%02u", static_cast<unsigned>(error_number));
    screen.fillSprite(TFT_BLACK);
    screen.fillArc(DISPLAY_WIDTH / 2, DISPLAY_HEIGHT / 2, 112, 118, 0.0f, 360.0f, TFT_RED);
    screen.setTextDatum(lgfx::textdatum_t::middle_center);
    screen.setTextColor(TFT_WHITE);
    screen.setTextSize(1);
    screen.loadFont(font);
    screen.drawString(code, DISPLAY_WIDTH / 2, 82);
    screen.unloadFont();
    screen.loadFont(font_small);
    screen.drawString(info ? info->title : "Fault", DISPLAY_WIDTH / 2, 132);
    screen.setTextColor(screen.color565(0xFF, 0xB0, 0x40));
    screen.drawString(info ? info->action : "Service needed", DISPLAY_WIDTH / 2, 164);
    screen.unloadFont();
    present_screen_frame(false);
}

/* =========================================================
 * EOL station test patterns
 * 0 red, 1 green, 2 blue, 3 white, 4 black,
 * 5 grid + edge ring + label (alignment / dead pixels / round mask)
 * ========================================================= */

void display_show_test_pattern(uint8_t pattern)
{
    if (!display_ready || !sprite_ready) return;

    static const uint16_t solid[] = {TFT_RED, TFT_GREEN, TFT_BLUE, TFT_WHITE, TFT_BLACK};
    if (pattern < sizeof(solid) / sizeof(solid[0]))
    {
        screen.fillSprite(solid[pattern]);
        present_screen_frame(false);
        return;
    }

    screen.fillSprite(TFT_BLACK);
    for (int x = 0; x < DISPLAY_WIDTH; x += 20)
    {
        screen.drawFastVLine(x, 0, DISPLAY_HEIGHT, TFT_DARKGREY);
    }
    for (int y = 0; y < DISPLAY_HEIGHT; y += 20)
    {
        screen.drawFastHLine(0, y, DISPLAY_WIDTH, TFT_DARKGREY);
    }
    screen.drawFastVLine(DISPLAY_WIDTH / 2, 0, DISPLAY_HEIGHT, TFT_WHITE);
    screen.drawFastHLine(0, DISPLAY_HEIGHT / 2, DISPLAY_WIDTH, TFT_WHITE);
    screen.drawCircle(DISPLAY_WIDTH / 2, DISPLAY_HEIGHT / 2, DISPLAY_WIDTH / 2 - 1, TFT_RED);
    screen.drawCircle(DISPLAY_WIDTH / 2, DISPLAY_HEIGHT / 2, DISPLAY_WIDTH / 2 - 4, TFT_GREEN);
    screen.drawCircle(DISPLAY_WIDTH / 2, DISPLAY_HEIGHT / 2, DISPLAY_WIDTH / 2 - 7, TFT_BLUE);
    screen.setTextDatum(lgfx::textdatum_t::middle_center);
    screen.setTextColor(TFT_WHITE, TFT_BLACK);
    screen.setTextSize(1);
    screen.loadFont(font_small);
    screen.drawString("EOL TEST", DISPLAY_WIDTH / 2, DISPLAY_HEIGHT / 2 - 30);
    screen.unloadFont();
    present_screen_frame(false);
}

/* =========================================================
 * Boot logo
 * ========================================================= */

void display_show_frost_logo()
{
    if (!display_ready)
    {
        return;
    }

    ESP_LOGI(TAG, "Showing Frost boot logo");

    /*
     * Keep the boot logo inside the same full-screen sprite pipeline used
     * by the rest of the UI.  This makes the logo the valid "old frame"
     * for the first Home cross-fade instead of bypassing the framebuffer.
     */
    if (sprite_ready)
    {
        screen.setSwapBytes(true);
        push_asset(screen, 0, 0, FROST_LOGO_WIDTH, FROST_LOGO_HEIGHT, DisplayAsset::FROST_LOGO);

        present_screen_frame(false);
        boot_transition_pending = true;
        return;
    }

    /* Fallback only if sprite allocation failed. */
    display.setSwapBytes(true);
    push_asset(display, 0, 0, FROST_LOGO_WIDTH, FROST_LOGO_HEIGHT, DisplayAsset::FROST_LOGO);
}


/* =========================================================
 * First-boot onboarding QR
 * ========================================================= */
static constexpr char WEB_APP_URL[] = "https://habit.frostactive.com/";

static void draw_onboarding_qr(esp_qrcode_handle_t qrcode)
{
    const int size = esp_qrcode_get_size(qrcode);
    static constexpr int QUIET = 4;
    static constexpr int MAX_PIXELS = 200;
    const int total = size + QUIET * 2;
    int scale = MAX_PIXELS / total;
    if (scale < 1) scale = 1;
    const int pixels = total * scale;
    const int ox = (DISPLAY_WIDTH - pixels) / 2;
    const int oy = (DISPLAY_HEIGHT - pixels) / 2;

    screen.fillSprite(TFT_WHITE);

    for (int y=0; y<size; ++y)
    {
        for (int x=0; x<size; ++x)
        {
            if (esp_qrcode_get_module(qrcode,x,y))
            {
                screen.fillRect(
                    ox + (x + QUIET) * scale,
                    oy + (y + QUIET) * scale,
                    scale,
                    scale,
                    TFT_BLACK
                );
            }
        }
    }

    display.startWrite();
    screen.pushSprite(0,0);
    display.endWrite();
    display_mirror_frame_presented();
}

bool display_show_onboarding_qr()
{
    if (!display_ready || !sprite_ready) return false;

    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    cfg.display_func = draw_onboarding_qr;

    const esp_err_t err = esp_qrcode_generate(&cfg, WEB_APP_URL);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG,"QR generation failed: %s",esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG,"Onboarding QR shown: %s",WEB_APP_URL);
    return true;
}

void display_show_hydration_reminder()
{
    if (!display_ready || !sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, drinkwater1_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

void display_show_stretch_reminder()
{
    if (!display_ready || !sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, image_time_to_stretch_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

void display_show_eye_reminder()
{
    if (!display_ready || !sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, rule_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

void display_show_walk_reminder()
{
    if (!display_ready)
    {
        return;
    }

    if (!sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, short_walk_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

/*
 * Text-fit check (docs/DISPLAY_TEXT_RULES.md). Every text box must lie inside the round screen,
 * TEXT_FIT_MARGIN px in from its edge. A box that does not is logged once as TEXT_FIT_WARN, so a
 * bench log shows any screen whose text runs off the glass. tools/text_fit_check.py checks the
 * same rule on the PC before a build.
 */
static constexpr float TEXT_FIT_MARGIN = 6.0f;
static constexpr float TEXT_FIT_RADIUS = 120.0f - TEXT_FIT_MARGIN;

static bool text_box_fits(int x, int top, int w, int h)
{
    const int xs[2] = {x, x + w - 1};
    const int ys[2] = {top, top + h - 1};
    for (const int px : xs)
    {
        for (const int py : ys)
        {
            const float dx = static_cast<float>(px) - 119.5f;
            const float dy = static_cast<float>(py) - 119.5f;
            if (dx * dx + dy * dy > TEXT_FIT_RADIUS * TEXT_FIT_RADIUS) return false;
        }
    }
    return true;
}

static void text_fit_note(const char* text, int x, int top, int w, int h)
{
    if (text == nullptr || text_box_fits(x, top, w, h)) return;
    // Once per string and place, so a screen redrawn 25 times a second logs it once.
    static uint32_t warned[24] = {};
    static int warned_count = 0;
    uint32_t hash = 2166136261u ^ static_cast<uint32_t>(x * 31 + top);
    for (const char* c = text; *c; ++c) hash = (hash ^ static_cast<uint8_t>(*c)) * 16777619u;
    for (int i = 0; i < warned_count; ++i)
    {
        if (warned[i] == hash) return;
    }
    if (warned_count < static_cast<int>(sizeof(warned) / sizeof(warned[0]))) warned[warned_count++] = hash;
    ESP_LOGW(TAG, "TEXT_FIT_WARN \"%s\" at x=%d y=%d (%dx%d px) runs off the round screen", text, x, top, w, h);
}

/* The font's ascent above the baseline for the fit boxes: a VLW font's own "ascent" (the top of a
 * "d", the same figure tools/text_fit_check.py uses), else about 3/4 of the line height. */
static int font_ascent()
{
    const lgfx::IFont* font = screen.getFont();
    if (font != nullptr && font->getType() == lgfx::IFont::font_type_t::ft_vlw)
    {
        const int ascent = static_cast<const lgfx::VLWfont*>(font)->ascent;
        if (ascent > 0) return ascent;
    }
    return (screen.fontHeight() * 3) / 4;
}

/* The box drawString(text, x, y) covers with the font and datum in use now. */
static void text_box_for(const char* text, int x, int y, int* left, int* top, int* w, int* h)
{
    *w = screen.textWidth(text);
    *h = screen.fontHeight();
    const int datum = static_cast<int>(screen.getTextDatum());
    const int horizontal = datum & 3;   // 0 left, 1 centre, 2 right
    const int vertical = datum & ~3;    // 0 top, 4 middle, 8 bottom, 16 baseline
    *left = horizontal == 1 ? x - *w / 2 : horizontal == 2 ? x - *w : x;
    if (vertical == 4) *top = y - *h / 2;
    else if (vertical == 8) *top = y - *h;
    else if (vertical == 16)
    {
        // Baseline: the font's real ascent above it, the line height from there down.
        const int ascent = font_ascent();
        *top = y - ascent;
        *h = std::max(*h, ascent);
    }
    else *top = y;
}

/* drawString with the text-fit check: use it for every new screen's text. */
static void draw_text_checked(const char* text, int x, int y)
{
    int left = 0, top = 0, w = 0, h = 0;
    text_box_for(text, x, y, &left, &top, &w, &h);
    text_fit_note(text, left, top, w, h);
    screen.drawString(text, x, y);
}

/*
 * Bottom island for short screen text (docs/DISPLAY_TEXT_RULES.md): a small black pill, the
 * action-log island's look, as wide as its one or two lines of font_small. Text goes here
 * instead of over the picture. Keep each line within tools/text_fit_check.py's limits.
 */
static void draw_text_island(const char* line1, const char* line2, uint16_t colour1)
{
    constexpr int BOTTOM = 210, PAD_X = 12, LINE_H = 16;
    screen.loadFont(font_small);
    screen.setTextSize(1);
    const int w1 = line1 ? screen.textWidth(line1) : 0;
    const int w2 = line2 ? screen.textWidth(line2) : 0;
    const int w = std::max(64, std::max(w1, w2) + 2 * PAD_X);
    const int h = line2 ? 44 : 28;
    const int x = 120 - w / 2, y = BOTTOM - h;
    screen.fillRoundRect(x, y, w, h, h / 2, TFT_BLACK);
    screen.drawRoundRect(x, y, w, h, h / 2, lgfx::color565(0x1E, 0x3E, 0x54));
    screen.setTextDatum(lgfx::textdatum_t::middle_center);
    if (line1)
    {
        screen.setTextColor(colour1);
        draw_text_checked(line1, 120, line2 ? y + 6 + LINE_H / 2 : y + h / 2);
    }
    if (line2)
    {
        screen.setTextColor(lgfx::color565(0xB4, 0x9C, 0xF2));
        draw_text_checked(line2, 120, y + 6 + LINE_H + LINE_H / 2);
    }
    screen.setTextDatum(lgfx::textdatum_t::baseline_left);
    screen.unloadFont();
}

static const char* face_caption = nullptr;

void display_set_face_caption(const char* text)
{
    face_caption = (text && text[0]) ? text : nullptr;
}

/* Caption in the bottom band (baseline y 206, at most 136 px wide, the round screen's width there
 * less the text-fit margin): the eyes sit around y 106, so the text never covers the eye
 * animation. Shown from 0.6 s into the face. */
static void draw_face_caption(uint32_t t_ms)
{
    if (!face_caption || t_ms < 600) return;
    screen.setFont(&lgfx::fonts::FreeSansBold9pt7b);
    screen.setTextSize(1.0f);
    constexpr int CAPTION_MAX_W = 136;
    if (screen.textWidth(face_caption) > CAPTION_MAX_W)
        screen.setTextSize(static_cast<float>(CAPTION_MAX_W) / static_cast<float>(screen.textWidth(face_caption)));
    screen.setTextDatum(lgfx::textdatum_t::baseline_center);
    screen.setTextColor(lgfx::color565(0xEA, 0xF5, 0xFC));
    draw_text_checked(face_caption, 120, 206);
    screen.setTextSize(1.0f);
}

void display_show_aura_face(AuraExpr expr, uint32_t t_ms, bool first_frame, bool show_label)
{
    if (!display_ready || !sprite_ready) return;
    aura_draw_face(screen, expr, t_ms, show_label);
    draw_face_caption(t_ms);
    present_screen_frame(first_frame);
    normal_reminder_visible = true;
}

bool display_show_aura_live(int index, uint32_t t_ms, bool first_frame, bool show_label)
{
    if (!display_ready || !sprite_ready) return true;   // nothing to draw on; keep playing
    if (!aura_draw_live(screen, index, t_ms, show_label)) return false;
    draw_face_caption(t_ms);
    present_screen_frame(first_frame);
    normal_reminder_visible = true;
    return true;
}

void display_show_aura_card(AuraCard card, const AuraCardStats& stats, const char* time_text, const char* message)
{
    if (!display_ready || !sprite_ready) return;
    aura_draw_card(screen, card, stats, time_text, message);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

void display_show_bottle_clean_reminder()
{
    if (!display_ready)
    {
        return;
    }

    if (!sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, bottle_clean_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}


/* =========================================================
 * Reminder text helpers
 * ========================================================= */

/*
 * text_align values:
 *
 * 0 = left
 * 1 = center
 * 2 = right
 */
static lgfx::textdatum_t get_reminder_text_datum(
    uint8_t text_align
)
{
    switch (text_align)
    {
        case 0:
            return lgfx::textdatum_t::middle_left;

        case 2:
            return lgfx::textdatum_t::middle_right;

        case 1:
        default:
            return lgfx::textdatum_t::middle_center;
    }
}

/*
 * Draws one line of reminder text.
 *
 * text_x and text_y come from the JSON.
 */
static void draw_single_line_reminder_text(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align
)
{
    if (label == nullptr)
    {
        label = "";
    }

    screen.setTextDatum(
        get_reminder_text_datum(
            text_align
        )
    );

    screen.setTextColor(
        text_color
    );

    screen.setTextSize(
        text_size > 0
            ? text_size
            : 1
    );

    screen.drawString(
        label,
        text_x,
        text_y
    );
}

/*
 * Wraps long labels into multiple lines.
 *
 * text_x is used as the center X position.
 * text_y is the first line Y position.
 */
static void draw_wrapped_reminder_text(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint16_t maximum_width
)
{
    if (
        label == nullptr ||
        label[0] == '\0'
    )
    {
        return;
    }

    const uint8_t final_text_size =
        text_size > 0
            ? text_size
            : 1;

    screen.setTextSize(
        final_text_size
    );

    screen.setTextColor(
        text_color
    );

    screen.setTextDatum(
        lgfx::textdatum_t::middle_center
    );

    char source[REMINDER_LABEL_LENGTH] = {};
    char current_line[REMINDER_LABEL_LENGTH] = {};
    char test_line[REMINDER_LABEL_LENGTH] = {};

    snprintf(
        source,
        sizeof(source),
        "%s",
        label
    );

    int16_t line_height =
        static_cast<int16_t>(screen.fontHeight());

    if (line_height <= 0)
    {
        line_height = static_cast<int16_t>(12 * final_text_size);
    }

    int16_t current_y = text_y;

    char* save_pointer = nullptr;

    char* word =
        strtok_r(
            source,
            " ",
            &save_pointer
        );

    while (word != nullptr)
    {
        if (current_line[0] == '\0')
        {
            snprintf(
                test_line,
                sizeof(test_line),
                "%s",
                word
            );
        }
        else
        {
            strncpy(
                test_line,
                current_line,
                sizeof(test_line) - 1
            );

            test_line[sizeof(test_line) - 1] = '\0';

            size_t remaining =
                sizeof(test_line) -
                strlen(test_line) - 1;

            if (remaining > 0)
            {
                strncat(
                    test_line,
                    " ",
                    remaining
                );
            }

            remaining =
                sizeof(test_line) -
                strlen(test_line) - 1;

            if (remaining > 0)
            {
                strncat(
                    test_line,
                    word,
                    remaining
                );
            }
        }

        const int32_t measured_width =
            screen.textWidth(
                test_line
            );

        if (
            measured_width <= maximum_width ||
            current_line[0] == '\0'
        )
        {
            snprintf(
                current_line,
                sizeof(current_line),
                "%s",
                test_line
            );
        }
        else
        {
            screen.drawString(
                current_line,
                text_x,
                current_y
            );

            current_y += line_height;

            snprintf(
                current_line,
                sizeof(current_line),
                "%s",
                word
            );
        }

        word =
            strtok_r(
                nullptr,
                " ",
                &save_pointer
            );
    }

    if (current_line[0] != '\0')
    {
        screen.drawString(
            current_line,
            text_x,
            current_y
        );
    }
}

/*
 * Selects single-line or wrapped drawing.
 */
static void draw_configured_reminder_text(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align,
    uint16_t text_width
)
{
    if (
        label == nullptr ||
        label[0] == '\0'
    )
    {
        return;
    }

    screen.setTextSize(
        text_size > 0
            ? text_size
            : 1
    );

    const int32_t measured_width =
        screen.textWidth(
            label
        );

    if (
        text_width > 0 &&
        measured_width >
            static_cast<int32_t>(
                text_width
            )
    )
    {
        draw_wrapped_reminder_text(
            label,
            text_x,
            text_y,
            text_size,
            text_color,
            text_width
        );

        return;
    }

    draw_single_line_reminder_text(
        label,
        text_x,
        text_y,
        text_size,
        text_color,
        text_align
    );
}

/* =========================================================
 * Medication reminder
 * ========================================================= */

void display_show_medication_reminder(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align,
    uint16_t text_width
)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }

    ESP_LOGI(
        TAG,
        "Showing medication reminder: %s at x=%d y=%d",
        label != nullptr
            ? label
            : "",
        text_x,
        text_y
    );

    /*
     * Draw the medication background into the sprite.
     */
    screen.setSwapBytes(true);

    screen.pushImage(
        0,
        0,
        DISPLAY_WIDTH,
        DISPLAY_HEIGHT,
        medication_background_data
    );

    /*
     * Match the custom-reminder and Arduino UI by using
     * font_regular for medication labels as well.
     */
    screen.loadFont(font_regular);
    screen.setTextSize(1);

    draw_configured_reminder_text(
        label,
        text_x,
        text_y,
        1,
        text_color,
        text_align,
        text_width
    );

    screen.unloadFont();

    /*
     * Send completed sprite to the display.
     */
    present_screen_frame(true);
    normal_reminder_visible = true;
}

/* =========================================================
 * Custom reminder
 * ========================================================= */

void display_show_custom_reminder(
    const char* label,
    int16_t text_x,
    int16_t text_y,
    uint8_t text_size,
    uint16_t text_color,
    uint8_t text_align,
    uint16_t text_width
)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }

    ESP_LOGI(
        TAG,
        "Showing custom reminder: %s at x=%d y=%d",
        label != nullptr
            ? label
            : "",
        text_x,
        text_y
    );

    /*
     * Draw the custom reminder background into the sprite.
     */
    screen.setSwapBytes(true);

    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, DisplayAsset::CLOCK_BG);

    /*
     * Draw a clean, compact notification bell instead of the dynamic
     * "REMINDER" heading.  Its visual centre shares the same Y position
     * as the FROST, FOCUS and BREAK headings.
     */
    static constexpr int BELL_X = 120;
    static constexpr int BELL_Y = 45;
    static constexpr uint16_t BELL_COLOR = TFT_WHITE;

    // Top loop and rounded bell body.
    screen.fillCircle(BELL_X, BELL_Y - 14, 3, BELL_COLOR);
    screen.fillRoundRect(BELL_X - 9, BELL_Y - 11, 18, 20, 9, BELL_COLOR);

    // Flared skirt, smooth lower rim and clapper.
    screen.fillTriangle(
        BELL_X - 9,  BELL_Y + 3,
        BELL_X + 9,  BELL_Y + 3,
        BELL_X + 13, BELL_Y + 10,
        BELL_COLOR
    );
    screen.fillTriangle(
        BELL_X - 9,  BELL_Y + 3,
        BELL_X - 13, BELL_Y + 10,
        BELL_X + 13, BELL_Y + 10,
        BELL_COLOR
    );
    screen.fillRoundRect(BELL_X - 13, BELL_Y + 8, 26, 4, 2, BELL_COLOR);
    screen.fillCircle(BELL_X, BELL_Y + 15, 3, BELL_COLOR);

    // Small ringing marks make the icon clearer at 240 x 240 resolution.
    screen.drawLine(BELL_X - 15, BELL_Y - 8, BELL_X - 18, BELL_Y - 4, BELL_COLOR);
    screen.drawLine(BELL_X + 15, BELL_Y - 8, BELL_X + 18, BELL_Y - 4, BELL_COLOR);

    /*
     * Keep the user-configured custom reminder label exactly as before.
     * font_regular remains the label font.
     */
    screen.loadFont(font_regular);
    screen.setTextSize(1);

    draw_configured_reminder_text(
        label,
        text_x,
        text_y,
        1,
        text_color,
        text_align,
        text_width
    );

    screen.unloadFont();

    /*
     * Push completed sprite.
     */
    present_screen_frame(true);
    normal_reminder_visible = true;
}

/* =========================================================
 * Meditation reminder
 * ========================================================= */

void display_show_meditation_reminder()
{
    if (!display_ready)
    {
        return;
    }

    ESP_LOGI(
        TAG,
        "Showing meditation reminder"
    );

    /*
     * Meditation is already a complete image,
     * so it can be sent directly to the display.
     */
    if (!sprite_ready) return;
    screen.setSwapBytes(true);
    screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, meditation_data);
    present_screen_frame(true);
    normal_reminder_visible = true;
}

/* =========================================================
 * Pomodoro display
 * ========================================================= */

static void draw_pomodoro_counter(
    const char* heading,
    uint32_t remaining_seconds,
    uint32_t total_seconds,
    const PomodoroCounterStyle& style,
    uint16_t arc_color,
    const char* island,
    const char* heading_override
)
{
    if (heading_override != nullptr)
    {
        heading = heading_override;   // "PAUSED" while the bottle is off the dock
    }
    if (
        !display_ready ||
        !sprite_ready
    )
    {
        return;
    }

    const uint32_t minutes =
        remaining_seconds / 60U;

    const uint32_t seconds =
        remaining_seconds % 60U;

    char timer_text[16] = {};

    std::snprintf(
        timer_text,
        sizeof(timer_text),
        "%02lu:%02lu",
        static_cast<unsigned long>(minutes),
        static_cast<unsigned long>(seconds)
    );

    /*
     * Redraw the complete background before drawing the new
     * timer and progress arc.
     */
    screen.setSwapBytes(true);

    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, DisplayAsset::CLOCK_BG);

    /*
     * Match the circular progress indicator from the Arduino
     * Pomodoro screen.
     *
     * It begins at 12 o'clock (270 degrees) and grows clockwise
     * as the current focus or break stage elapses.
     */
    uint32_t elapsed_seconds = 0;

    if (total_seconds > remaining_seconds)
    {
        elapsed_seconds =
            total_seconds - remaining_seconds;
    }

    float progress = 0.0f;

    if (total_seconds > 0U)
    {
        progress =
            static_cast<float>(elapsed_seconds) /
            static_cast<float>(total_seconds);
    }

    if (progress < 0.0f)
    {
        progress = 0.0f;
    }
    else if (progress > 1.0f)
    {
        progress = 1.0f;
    }

    const float start_angle = 270.0f;
    const float end_angle =
        start_angle + progress * 360.0f;

    /*
     * Keep the thin circular frame used by the Arduino UI.
     */
    screen.drawCircle(
        POMODORO_CENTER_X,
        POMODORO_CENTER_Y,
        POMODORO_CLOCK_RADIUS,
        TFT_BLACK
    );

    /*
     * Avoid calling fillArc with a zero-length angle because
     * some LovyanGFX versions may interpret equal angles as a
     * complete circle.
     */
    if (elapsed_seconds > 0U)
    {
        screen.fillArc(
            POMODORO_CENTER_X,
            POMODORO_CENTER_Y,
            POMODORO_PROGRESS_RADIUS,
            POMODORO_PROGRESS_RADIUS +
                POMODORO_PROGRESS_WIDTH - 1,
            start_angle,
            end_angle,
            arc_color
        );
    }

    /*
     * Dynamic Pomodoro heading uses font_regular for both Focus and Break.
     */
    screen.loadFont(font_regular);
    screen.setTextDatum(lgfx::textdatum_t::middle_center);
    screen.setTextColor(TFT_WHITE);
    screen.setTextSize(1);
    screen.drawString(heading != nullptr ? heading : "", 120, 45);
    screen.unloadFont();

    /*
     * Keep the existing timer font and JSON-configurable timer position.
     */
    screen.loadFont(font);

    screen.setTextDatum(
        get_reminder_text_datum(
            style.text_align
        )
    );

    screen.setTextColor(
        style.text_color
    );

    screen.setTextSize(1);

    screen.drawString(
        timer_text,
        style.x,
        style.y
    );

    screen.unloadFont();

    // FR-POM-05/06: one short line in the bottom island, below the timer.
    if (island != nullptr)
    {
        draw_text_island(island, nullptr, TFT_WHITE);
    }

    present_screen_frame(false);
    normal_reminder_visible = false;
}

void display_show_pomodoro_focus(
    uint32_t remaining_seconds,
    uint32_t total_seconds,
    const PomodoroCounterStyle& style,
    const char* island,
    const char* heading
)
{
    draw_pomodoro_counter(
        "FOCUS",
        remaining_seconds,
        total_seconds,
        style,
        POMODORO_FOCUS_ARC_COLOR,
        island,
        heading
    );
}

void display_show_pomodoro_break(
    uint32_t remaining_seconds,
    uint32_t total_seconds,
    const PomodoroCounterStyle& style,
    const char* island,
    const char* heading
)
{
    draw_pomodoro_counter(
        "BREAK",
        remaining_seconds,
        total_seconds,
        style,
        POMODORO_BREAK_ARC_COLOR,
        island,
        heading
    );
}

/*
 * Action Log RGB565 colours in decimal format.
 * Change only these values to customize the Dynamic Island colours.
 */
static constexpr uint16_t ACTION_LOG_BACKGROUND_COLOR = 0;      // Black
static constexpr uint16_t ACTION_LOG_TEXT_COLOR = 65535;        // White
static constexpr uint16_t ACTION_LOG_BOTTLE_COLOR = 65535;       // Green
static constexpr uint16_t ACTION_LOG_BLUETOOTH_COLOR = 65504;      // Blue
static constexpr uint16_t ACTION_LOG_VOLUME_COLOR = 65535;         // White
static constexpr uint16_t ACTION_LOG_OTA_COLOR = 2047;          // Cyan
static constexpr uint16_t ACTION_LOG_WATER_COLOR = 65504;        // Cyan
static constexpr uint16_t ACTION_LOG_SHADOW_COLOR = 0;       // Dark shadow
static constexpr uint16_t ACTION_LOG_OUTLINE_COLOR = 0;     // Dark grey-blue
static constexpr uint16_t ACTION_LOG_MUTED_COLOR = 31727;       // Dark grey

static float action_log_smoothstep(float value)
{
    if (value <= 0.0f)
    {
        return 0.0f;
    }

    if (value >= 1.0f)
    {
        return 1.0f;
    }

    return value * value * (3.0f - (2.0f * value));
}

static void draw_action_log_bottle_icon(int center_x, int center_y, uint16_t color)
{
    // Small bottle silhouette designed for the compact island state.
    screen.fillRoundRect(center_x - 4, center_y - 8, 8, 4, 1, color);
    screen.fillRoundRect(center_x - 6, center_y - 5, 12, 14, 3, color);
    screen.fillRect(center_x - 3, center_y - 10, 6, 3, color);

    // Water line/detail.
    screen.drawFastHLine(center_x - 4, center_y + 3, 8, ACTION_LOG_WATER_COLOR);
}

static void draw_action_log_bluetooth_icon(
    int center_x,
    int center_y,
    uint16_t color
)
{
    // Simple Bluetooth rune.
    screen.drawFastVLine(center_x, center_y - 9, 19, color);
    screen.drawLine(center_x, center_y - 9, center_x + 6, center_y - 3, color);
    screen.drawLine(center_x + 6, center_y - 3, center_x - 5, center_y + 5, color);
    screen.drawLine(center_x - 5, center_y - 5, center_x + 6, center_y + 3, color);
    screen.drawLine(center_x + 6, center_y + 3, center_x, center_y + 9, color);
}

static void draw_action_log_volume_icon(
    int center_x,
    int center_y,
    uint16_t color,
    bool muted
)
{
    screen.fillRect(center_x - 8, center_y - 3, 4, 7, color);
    screen.fillTriangle(
        center_x - 4, center_y - 5,
        center_x + 2, center_y - 9,
        center_x + 2, center_y + 9,
        color
    );

    if (muted)
    {
        screen.drawLine(center_x + 5, center_y - 5, center_x + 11, center_y + 5, color);
        screen.drawLine(center_x + 11, center_y - 5, center_x + 5, center_y + 5, color);
        return;
    }

    screen.drawLine(center_x + 5, center_y - 4, center_x + 8, center_y - 1, color);
    screen.drawFastVLine(center_x + 8, center_y - 1, 3, color);
    screen.drawLine(center_x + 8, center_y + 1, center_x + 5, center_y + 4, color);

    screen.drawLine(center_x + 9, center_y - 7, center_x + 12, center_y - 4, color);
    screen.drawFastVLine(center_x + 12, center_y - 4, 9, color);
    screen.drawLine(center_x + 12, center_y + 4, center_x + 9, center_y + 7, color);
}

/*
 * Word-wrap an island message to the text area width (font_small must be loaded).
 * Returns the number of lines (1 to ACTION_LOG_MAX_LINES); a word longer than a line is cut.
 */
static constexpr int ACTION_LOG_MAX_LINES = 4;

static int wrap_action_log_message(const char* text, int max_width, char lines[][64])
{
    int count = 0;
    const char* p = text;
    while (*p && count < ACTION_LOG_MAX_LINES)
    {
        while (*p == ' ') ++p;
        if (!*p) break;
        char line[64] = {};
        size_t len = 0;
        const char* best_end = nullptr;   // end of the last word that fits
        const char* q = p;
        while (*q)
        {
            const char* word_end = q;
            while (*word_end && *word_end != ' ') ++word_end;
            char trial[64] = {};
            const size_t trial_len = std::min<size_t>(static_cast<size_t>(word_end - p), sizeof(trial) - 1);
            std::memcpy(trial, p, trial_len);
            if (screen.textWidth(trial) > max_width) break;
            best_end = word_end;
            len = trial_len;
            std::memcpy(line, trial, len + 1);
            q = word_end;
            while (*q == ' ') ++q;
        }
        if (!best_end)
        {
            // One word wider than the line: cut it where it still fits.
            while (*q && *q != ' ' && len < sizeof(line) - 1)
            {
                line[len] = *q;
                line[len + 1] = '\0';
                if (screen.textWidth(line) > max_width)
                {
                    line[len] = '\0';
                    break;
                }
                ++len;
                ++q;
            }
            if (len == 0) break;
            best_end = p + len;
        }
        std::memcpy(lines[count], line, sizeof(line));
        ++count;
        p = best_end;
    }
    if (count == 0)
    {
        lines[0][0] = '\0';
        count = 1;
    }
    return count;
}

static void draw_action_log_overlay()
{
    ActionLogSnapshot snapshot;

    if (!action_log_get_snapshot(snapshot))
    {
        return;
    }

    /*
     * Dynamic-Island-style presentation:
     *   1. starts as a compact black pill,
     *   2. expands smoothly to reveal the message,
     *   3. collapses before a temporary bottle event disappears.
     *
     * This changes only the Action Log graphics. Bottle-clean remains a
     * normal full-screen reminder like Walk, Stretch and Eye Break.
     */
    static constexpr uint32_t ENTER_ANIMATION_MS = 280;
    static constexpr uint32_t EXIT_ANIMATION_MS = 220;

    float expansion = action_log_smoothstep(
        static_cast<float>(snapshot.visible_elapsed_ms) /
        static_cast<float>(ENTER_ANIMATION_MS)
    );

    if (!snapshot.ota_active &&
        snapshot.visible_remaining_ms > 0 &&
        snapshot.visible_remaining_ms < EXIT_ANIMATION_MS)
    {
        const float exit_expansion = action_log_smoothstep(
            static_cast<float>(snapshot.visible_remaining_ms) /
            static_cast<float>(EXIT_ANIMATION_MS)
        );

        if (exit_expansion < expansion)
        {
            expansion = exit_expansion;
        }
    }

    static constexpr int COMPACT_WIDTH = 42;
    static constexpr int EXPANDED_WIDTH = 170;    // constant: long messages wrap and the island grows taller
    static constexpr int COMPACT_HEIGHT = 28;
    static constexpr int EXPANDED_HEIGHT = 42;    // one line
    static constexpr int MAX_CORNER_RADIUS = EXPANDED_HEIGHT / 2;
    static constexpr int ISLAND_CENTER_X = 120;
    static constexpr int ISLAND_BOTTOM_MARGIN = 30;

    const bool has_icon = snapshot.source == ActionLogSource::BOTTLE ||
                          snapshot.source == ActionLogSource::BLUETOOTH ||
                          snapshot.source == ActionLogSource::VOLUME;
    // Text area of the fully expanded island: right of the icon, or the whole width.
    const int text_left_offset = has_icon ? 39 : 12;
    const int text_width = EXPANDED_WIDTH - text_left_offset - (has_icon ? 10 : 12);

    screen.loadFont(font_small);
    screen.setTextSize(1);
    char lines[ACTION_LOG_MAX_LINES][64] = {};
    const int line_count = wrap_action_log_message(snapshot.message, text_width, lines);
    const int line_height = screen.fontHeight() + 2;
    const int target_height = line_count <= 1 ? EXPANDED_HEIGHT : EXPANDED_HEIGHT + (line_count - 1) * line_height;

    const int island_width = COMPACT_WIDTH + static_cast<int>(
        static_cast<float>(EXPANDED_WIDTH - COMPACT_WIDTH) * expansion
    );
    const int island_height = COMPACT_HEIGHT + static_cast<int>(
        static_cast<float>(target_height - COMPACT_HEIGHT) * expansion
    );
    const int island_x = ISLAND_CENTER_X - (island_width / 2);
    const int island_y = DISPLAY_HEIGHT - ISLAND_BOTTOM_MARGIN - island_height;
    const int corner_radius = std::min(island_height / 2, MAX_CORNER_RADIUS);

    // Soft shadow gives the island separation from the clock background.
    screen.fillRoundRect(
        island_x + 1,
        island_y + 2,
        island_width,
        island_height,
        corner_radius,
        ACTION_LOG_SHADOW_COLOR
    );

    screen.fillRoundRect(
        island_x,
        island_y,
        island_width,
        island_height,
        corner_radius,
        ACTION_LOG_BACKGROUND_COLOR
    );

    uint16_t accent = ACTION_LOG_BOTTLE_COLOR;

    if (snapshot.source == ActionLogSource::BLUETOOTH)
    {
        accent = ACTION_LOG_BLUETOOTH_COLOR;
    }
    else if (snapshot.source == ActionLogSource::VOLUME)
    {
        accent = ACTION_LOG_VOLUME_COLOR;
    }
    else if (snapshot.source == ActionLogSource::OTA)
    {
        accent = ACTION_LOG_OTA_COLOR;
    }

    // A subtle outline appears as the island expands.
    if (expansion > 0.35f)
    {
        screen.drawRoundRect(
            island_x,
            island_y,
            island_width,
            island_height,
            corner_radius,
            ACTION_LOG_OUTLINE_COLOR
        );
    }

    int icon_x = ISLAND_CENTER_X;
    if (expansion > 0.15f)
    {
        icon_x = island_x + 22;
    }
    // One line: the icon sits in the middle. Several lines: beside the first line.
    const int icon_y = line_count <= 1 ? island_y + (island_height / 2) : island_y + (EXPANDED_HEIGHT / 2);

    // Bottle, Bluetooth and Volume use symbols inside the Action Log.
    // OTA uses text only; its progress is shown by the full-screen arc.
    if (snapshot.source == ActionLogSource::BLUETOOTH)
    {
        draw_action_log_bluetooth_icon(icon_x, icon_y, accent);
    }
    else if (snapshot.source == ActionLogSource::BOTTLE)
    {
        draw_action_log_bottle_icon(icon_x, icon_y, accent);
    }
    else if (snapshot.source == ActionLogSource::VOLUME)
    {
        const bool muted = std::strcmp(snapshot.message, "Muted") == 0;
        draw_action_log_volume_icon(icon_x, icon_y, accent, muted);
    }

    // Reveal text only after enough room exists, preventing overlap during entry.
    if (expansion > 0.55f)
    {
        screen.setTextDatum(lgfx::textdatum_t::middle_center);
        screen.setTextColor(ACTION_LOG_TEXT_COLOR);

        int text_center_x = ISLAND_CENTER_X;
        if (has_icon)
        {
            const int text_area_left = island_x + 39;
            const int text_area_right = island_x + island_width - 10;
            text_center_x = text_area_left +
                ((text_area_right - text_area_left) / 2);
        }

        // Lines centred in the island; a one-line message lands exactly where it always did.
        const int first_line_y = island_y + (island_height / 2) - ((line_count - 1) * line_height) / 2;
        for (int i = 0; i < line_count; ++i)
        {
            screen.drawString(lines[i], text_center_x, first_line_y + i * line_height);
        }
    }
    screen.unloadFont();
}

static void draw_ota_full_screen_progress_arc()
{
    ActionLogSnapshot snapshot;

    if (!action_log_get_snapshot(snapshot) ||
        snapshot.source != ActionLogSource::OTA)
    {
        return;
    }

    static constexpr int ARC_RADIUS = 112;
    static constexpr int ARC_WIDTH = 7;
    static constexpr float ARC_START_ANGLE = 270.0f;
    static constexpr float INDETERMINATE_ARC_LENGTH = 80.0f;
    static constexpr uint64_t INDETERMINATE_ROTATION_MS = 1500ULL;

    /*
     * Wi-Fi connecting and update checking are indeterminate states.
     * Generate their animation directly from system time so the arc keeps
     * rotating even when the OTA task does not publish repeated progress
     * updates.
     */
    if (snapshot.indeterminate)
    {
        const uint64_t animation_ms =
            static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);

        const float rotation =
            static_cast<float>(
                animation_ms % INDETERMINATE_ROTATION_MS
            ) /
            static_cast<float>(INDETERMINATE_ROTATION_MS);

        const float arc_start = rotation * 360.0f;
        const float arc_end =
            arc_start + INDETERMINATE_ARC_LENGTH;

        if (arc_end <= 360.0f)
        {
            screen.fillArc(
                CLOCK_CENTER_X,
                CLOCK_CENTER_Y,
                ARC_RADIUS,
                ARC_RADIUS + ARC_WIDTH - 1,
                arc_start,
                arc_end,
                ACTION_LOG_OTA_COLOR
            );
        }
        else
        {
            screen.fillArc(
                CLOCK_CENTER_X,
                CLOCK_CENTER_Y,
                ARC_RADIUS,
                ARC_RADIUS + ARC_WIDTH - 1,
                arc_start,
                360.0f,
                ACTION_LOG_OTA_COLOR
            );

            screen.fillArc(
                CLOCK_CENTER_X,
                CLOCK_CENTER_Y,
                ARC_RADIUS,
                ARC_RADIUS + ARC_WIDTH - 1,
                0.0f,
                arc_end - 360.0f,
                ACTION_LOG_OTA_COLOR
            );
        }

        return;
    }

    if (snapshot.progress_percentage < 0)
    {
        return;
    }

    int percentage = snapshot.progress_percentage;

    if (percentage < 0)
    {
        percentage = 0;
    }
    else if (percentage > 100)
    {
        percentage = 100;
    }

    if (percentage == 0)
    {
        return;
    }

    const float progress_degrees =
        (static_cast<float>(percentage) / 100.0f) * 360.0f;

    const float arc_end =
        ARC_START_ANGLE + progress_degrees;

    if (arc_end <= 360.0f)
    {
        screen.fillArc(
            CLOCK_CENTER_X,
            CLOCK_CENTER_Y,
            ARC_RADIUS,
            ARC_RADIUS + ARC_WIDTH - 1,
            ARC_START_ANGLE,
            arc_end,
            ACTION_LOG_OTA_COLOR
        );
    }
    else
    {
        screen.fillArc(
            CLOCK_CENTER_X,
            CLOCK_CENTER_Y,
            ARC_RADIUS,
            ARC_RADIUS + ARC_WIDTH - 1,
            ARC_START_ANGLE,
            360.0f,
            ACTION_LOG_OTA_COLOR
        );

        screen.fillArc(
            CLOCK_CENTER_X,
            CLOCK_CENTER_Y,
            ARC_RADIUS,
            ARC_RADIUS + ARC_WIDTH - 1,
            0.0f,
            arc_end - 360.0f,
            ACTION_LOG_OTA_COLOR
        );
    }
}

[[maybe_unused]] static void draw_dnd_indicator()   // old home crescent; the new home draws its own moon
{
    if (!dnd_indicator_enabled)
    {
        return;
    }
    static constexpr int X = 187;
    static constexpr int Y = 64;
    static constexpr int R = 10;
    static constexpr uint16_t BG_COLOR = 0x10C2; // RGB565 background

    // Full moon disc.
    screen.fillCircle(X, Y, R, TFT_WHITE);

    // Bite out of it with the background color to leave a crescent.
    screen.fillCircle(X + 6, Y - 3, R, BG_COLOR);
}

void display_set_dnd_indicator(bool enabled)
{
    dnd_indicator_enabled = enabled;
}

/* =========================================================
 * Home screen (FROST Aura portal "Home screen")
 *
 * Same layout as the portal's drawHome(): navy background with glow and
 * ring track (home_bg.h), status ring r 113 3 px (green after a drink,
 * orange after 1 missed water reminder or 2 h, red after 2 missed or 5 h,
 * limits in dsp.ring_*), time y 92 (DM Sans Bold 68), water drop + dots on
 * an arc r 101 along the bottom (one dot ~250 ml, 4 to 10 dots, pitch 15),
 * next-reminder pill 35,116 170x44 with a 30x30 icon (home_icons.h) and two
 * lines of DM Sans Bold 18, DND moon y 30.
 * ========================================================= */
namespace
{
constexpr int HOME_TIME_BASELINE = 102;   // digits (home_font_clock) span y 58-103
constexpr int HOME_PILL_X = 35, HOME_PILL_Y = 125, HOME_PILL_W = 170, HOME_PILL_H = 44;   // 22 px below the digits
constexpr int HOME_TEXT_X = HOME_PILL_X + 50;
constexpr int HOME_TEXT_W = HOME_PILL_X + HOME_PILL_W - 12 - HOME_TEXT_X;
constexpr int HOME_LINE1_BASELINE = HOME_PILL_Y + 12 + 6;   // canvas "middle" + 6
constexpr int HOME_LINE2_BASELINE = HOME_PILL_Y + 32 + 6;
constexpr float HOME_RING_R = 113.0f, HOME_RING_W = 3.0f;   // status ring, same circle as the track in home_bg.h
constexpr float HOME_DOT_ARC_R = 101.0f, HOME_DOT_PITCH = 15.0f;

uint16_t home_rgb(uint32_t hex)
{
    return lgfx::color565((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
}

const char* home_type_name(ReminderType t)
{
    switch (t)
    {
    case ReminderType::HYDRATION: return "Hydrate";
    case ReminderType::STRETCH: return "Stretch";
    case ReminderType::EYE: return "Eye break";
    case ReminderType::WALK: return "Walk";
    case ReminderType::MEDITATION: return "Meditate";
    case ReminderType::MEDICATION: return "Medicine";
    case ReminderType::CUSTOM: return "Reminder";
    case ReminderType::BOTTLE_CLEAN: return "Rinse bottle";
    case ReminderType::SADHANA: return "Sadhana";
    default: return "Reminder";
    }
}

uint32_t home_accent(ReminderType t)
{
    switch (t)
    {
    case ReminderType::HYDRATION:
    case ReminderType::BOTTLE_CLEAN: return 0x29ABE2;
    case ReminderType::MEDITATION:
    case ReminderType::SADHANA: return 0xB49CF2;
    case ReminderType::MEDICATION: return 0xF2A65A;
    default: return 0x5DCAA5;
    }
}

/* Draw text left-aligned on a baseline, cut with ".." to fit max_w (portal homeFit). */
void home_fit_text(const char* text, int x, int y, int max_w, uint16_t color)
{
    char buf[REMINDER_LABEL_LENGTH + 4];
    std::snprintf(buf, sizeof(buf), "%s", text);
    if (screen.textWidth(buf) > max_w)
    {
        size_t n = std::strlen(buf);
        while (n > 0)
        {
            buf[--n] = '\0';
            char probe[sizeof(buf) + 4];
            std::snprintf(probe, sizeof(probe), "%s..", buf);
            if (screen.textWidth(probe) <= max_w) break;
        }
        std::strncat(buf, "..", sizeof(buf) - std::strlen(buf) - 1);
    }
    screen.setTextColor(color);
    screen.drawString(buf, x, y);
}

/* "in 44 min" / "at 18:30" / "Tue 09:00" (portal homeWhen). */
void home_when_text(time_t now, time_t due, char* out, size_t len)
{
    const double secs = std::difftime(due, now);
    const long wait = secs <= 0 ? 0 : static_cast<long>((secs + 59) / 60);
    std::tm n = {}, d = {};
    localtime_r(&now, &n);
    localtime_r(&due, &d);
    const bool same_day = n.tm_year == d.tm_year && n.tm_yday == d.tm_yday;
    static const char* const DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    if (wait <= 0) std::snprintf(out, len, "Now");
    else if (same_day && wait < 60) std::snprintf(out, len, "in %ld min", wait);
    else if (same_day) std::snprintf(out, len, "at %02d:%02d", d.tm_hour, d.tm_min);
    else std::snprintf(out, len, "%s %02d:%02d", DAYS[d.tm_wday % 7], d.tm_hour, d.tm_min);
}
}  // namespace

void display_show_home(const HomeScreenState& s)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }

    screen.setSwapBytes(true);
    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, DisplayAsset::HOME_BG);

    // Status ring: one thin full circle, coloured by how water reminders are being acknowledged
    // (portal homeStatus). No drink yet today and nothing missed: only the track shows.
    const uint32_t goal = s.goal_ml;
    {
        const unsigned missed = s.missed;
        const bool drank = s.last_drink > 0 && s.last_drink <= s.now;
        const double hours = drank ? std::difftime(s.now, s.last_drink) / 3600.0 : 0.0;
        uint32_t colour = 0;
        if (missed >= tune_u(TuneId::DISPLAY_RING_BAD_MISSED) || (drank && hours >= tune_f(TuneId::DISPLAY_RING_BAD_H)))
            colour = 0xE5484D;
        else if (missed >= tune_u(TuneId::DISPLAY_RING_WARN_MISSED) || (drank && hours >= tune_f(TuneId::DISPLAY_RING_WARN_H)))
            colour = 0xF2A65A;
        else if (drank)
            colour = 0x5DCAA5;
        if (colour)
        {
            screen.fillArc(120, 120, HOME_RING_R - HOME_RING_W / 2, HOME_RING_R + HOME_RING_W / 2,
                           0.0f, 360.0f, home_rgb(colour));
        }
    }

    // Dots along the bottom of the ring, after a drop. With reminders today: one dot per reminder
    // (all habits, by time), filled in the habit's colour once acknowledged. Without: one dot per
    // ~250 ml of the water goal, filled by water drunk. Up to 10 dots keep size 5 / pitch 15;
    // more (max 24) shrink to fit the same arc, which stays clear of the pill (about +/-50 deg).
    {
        static constexpr int DOT_ML = 250, DOTS_MIN = 4, DOTS_MAX = 10;
        static constexpr float DROP_GAP = 15.0f, ARC_MAX = 176.0f;   // px along the arc
        const bool by_reminder = s.dot_count > 0;
        int n = DOTS_MIN * 2;
        int filled = 0;
        if (by_reminder)
        {
            n = s.dot_count;
        }
        else if (goal > 0)
        {
            n = std::max(DOTS_MIN, std::min(DOTS_MAX, static_cast<int>((goal + DOT_ML / 2) / DOT_ML)));
            filled = std::min(n, static_cast<int>((static_cast<uint64_t>(s.ml) * n) / goal));
        }
        const float pitch = n <= DOTS_MAX ? HOME_DOT_PITCH
                                          : std::min(HOME_DOT_PITCH, (ARC_MAX - DROP_GAP) / static_cast<float>(n - 1));
        const float r = n <= DOTS_MAX ? 5.0f : std::max(2.0f, pitch * 0.36f);
        const float span = DROP_GAP + pitch * static_cast<float>(n - 1);   // drop centre to last dot centre
        auto at = [&](float along, float& x, float& y) {   // along = px from the drop, centred at 6 o'clock
            const float a = static_cast<float>(M_PI) / 2.0f + (span / 2.0f - along) / HOME_DOT_ARC_R;
            x = 120.0f + HOME_DOT_ARC_R * std::cos(a);
            y = 120.0f + HOME_DOT_ARC_R * std::sin(a);
        };
        float dx, dy;
        at(0.0f, dx, dy);
        const uint16_t drop = home_rgb(s.almost_empty ? 0xF2A65A : 0x29ABE2);
        screen.fillSmoothCircle(std::lround(dx), std::lround(dy + 2), 6, drop);
        screen.fillTriangle(std::lround(dx - 6), std::lround(dy + 1), std::lround(dx + 6), std::lround(dy + 1),
                            std::lround(dx), std::lround(dy - 10), drop);
        for (int i = 0; i < n; ++i)
        {
            float x, y;
            at(DROP_GAP + pitch * static_cast<float>(i), x, y);
            uint32_t colour = 0x1E3E54;
            if (by_reminder ? s.dot_done[i] : i < filled)
                colour = by_reminder ? home_accent(s.dot_type[i]) : 0x29ABE2;
            screen.fillSmoothCircle(std::lround(x), std::lround(y), r, home_rgb(colour));
        }
    }

    // Time. The colon (both dots) blinks once a second; hours and minutes stay put because the
    // colon's place is kept when it is off.
    {
        std::tm t = {};
        localtime_r(&s.now, &t);
        char hh[4], mm[4];
        std::snprintf(hh, sizeof(hh), "%02d", t.tm_hour);
        std::snprintf(mm, sizeof(mm), "%02d", t.tm_min);
        screen.loadFont(home_font_clock);
        screen.setTextSize(1);
        screen.setTextDatum(lgfx::textdatum_t::baseline_left);
        screen.setTextColor(TFT_WHITE);
        const int wh = screen.textWidth(hh), wc = screen.textWidth(":"), wm = screen.textWidth(mm);
        const int x = 120 - (wh + wc + wm) / 2;
        screen.drawString(hh, x, HOME_TIME_BASELINE);
        if ((t.tm_sec % 2) == 0) screen.drawString(":", x + wh, HOME_TIME_BASELINE);
        screen.drawString(mm, x + wh + wc, HOME_TIME_BASELINE);
        screen.unloadFont();
    }

    // Next reminder pill. It also shows water today (or Almost empty) when the bottle is calibrated:
    //   reminder due within 10 min -> reminder stays; 10 s after a drink -> water;
    //   otherwise reminder 8 s, water 4 s; no reminder left -> water. New content fades in over 0.4 s.
    enum class PillView : uint8_t { REMINDER, WATER };
    static uint32_t pill_seen_ml = UINT32_MAX;
    static int64_t pill_drink_until_us = 0, pill_view_since_us = 0;
    static PillView pill_shown = PillView::REMINDER;
    {
        const int64_t t_us = esp_timer_get_time();
        if (pill_seen_ml != UINT32_MAX && s.ml > pill_seen_ml) pill_drink_until_us = t_us + 10'000'000;
        pill_seen_ml = s.ml;
        PillView view = PillView::REMINDER;
        if (s.water_known)
        {
            const bool due_soon = s.has_next && std::difftime(s.next_due, s.now) <= 10 * 60;
            if (!s.has_next) view = PillView::WATER;
            else if (due_soon) view = PillView::REMINDER;
            else if (t_us < pill_drink_until_us) view = PillView::WATER;
            else view = ((t_us / 1000) % 12000) < 8000 ? PillView::REMINDER : PillView::WATER;
        }
        if (view != pill_shown)
        {
            pill_shown = view;
            pill_view_since_us = t_us;
        }
    }
    // Starts at 40% so the first frame after a switch is never an empty pill (home redraws every 250 ms).
    const float pill_fade =
        std::min(1.0f, 0.4f + static_cast<float>(esp_timer_get_time() - pill_view_since_us) / 500000.0f);
    auto pill_col = [&](uint32_t hex) {   // colour faded from the pill background
        constexpr uint32_t BG = 0x0C2B40;
        auto ch = [&](int sh) {
            const float a = static_cast<float>((BG >> sh) & 0xFF), b = static_cast<float>((hex >> sh) & 0xFF);
            return static_cast<uint32_t>(std::lround(a + (b - a) * pill_fade)) << sh;
        };
        return home_rgb(ch(16) | ch(8) | ch(0));
    };
    screen.fillSmoothRoundRect(HOME_PILL_X, HOME_PILL_Y, HOME_PILL_W, HOME_PILL_H, HOME_PILL_H / 2, home_rgb(0x0C2B40));
    screen.loadFont(home_font_pill);
    screen.setTextSize(1);
    screen.setTextDatum(lgfx::textdatum_t::baseline_left);
    if (pill_shown == PillView::WATER)
    {
        const int cx = HOME_PILL_X + 25, cy = HOME_PILL_Y + HOME_PILL_H / 2;
        const uint16_t drop = pill_col(s.almost_empty ? 0xF2A65A : 0x29ABE2);
        screen.fillSmoothCircle(cx, cy + 4, 8, drop);
        screen.fillTriangle(cx - 8, cy + 2, cx + 8, cy + 2, cx, cy - 12, drop);
        if (s.almost_empty)
        {
            screen.setTextColor(pill_col(0xF2A65A));
            screen.drawString("Almost empty", HOME_TEXT_X, HOME_LINE1_BASELINE);
            screen.setTextColor(pill_col(0xFFFFFF));
            screen.drawString("Refill bottle", HOME_TEXT_X, HOME_LINE2_BASELINE);
        }
        else
        {
            const bool met = s.ml >= s.goal_ml;
            char amount[24];
            std::snprintf(amount, sizeof(amount), "%.3g / %.3g L", s.ml / 1000.0, s.goal_ml / 1000.0);
            screen.setTextColor(pill_col(0xFFFFFF));
            screen.drawString(met ? "Goal met" : "Water today", HOME_TEXT_X, HOME_LINE1_BASELINE);
            home_fit_text(amount, HOME_TEXT_X, HOME_LINE2_BASELINE, HOME_TEXT_W, pill_col(met ? 0x5DCAA5 : 0x29ABE2));
        }
    }
    else if (!s.has_next)
    {
        const int cx = HOME_PILL_X + 25, cy = HOME_PILL_Y + HOME_PILL_H / 2;
        const uint16_t green = home_rgb(0x5DCAA5);
        screen.drawWideLine(cx - 7, cy, cx - 2, cy + 5, 1.5f, green);
        screen.drawWideLine(cx - 2, cy + 5, cx + 8, cy - 6, 1.5f, green);
        // Fixed words: drawn whole ("No reminders" runs ~5 px into the pill's right padding in DM Sans).
        screen.setTextColor(TFT_WHITE);
        screen.drawString("All clear", HOME_TEXT_X, HOME_LINE1_BASELINE);
        screen.setTextColor(home_rgb(0x8FB0B8));
        screen.drawString("No reminders", HOME_TEXT_X, HOME_LINE2_BASELINE);
    }
    else
    {
        // Sadhana has no icon of its own: it uses the meditation one.
        const int icon = static_cast<int>(s.next_type == ReminderType::SADHANA ? ReminderType::MEDITATION : s.next_type);
        if (icon >= 0 && icon < HOME_ICON_COUNT && pill_fade >= 0.5f)   // bitmap: shown from mid-fade
        {
            push_asset(screen, HOME_PILL_X + 10, HOME_PILL_Y + (HOME_PILL_H - HOME_ICON_SIZE) / 2,
                       HOME_ICON_SIZE, HOME_ICON_SIZE, DisplayAsset::HOME_ICONS,
                       static_cast<size_t>(icon) * HOME_ICON_SIZE * HOME_ICON_SIZE);
        }
        const bool use_label = (s.next_type == ReminderType::MEDICATION || s.next_type == ReminderType::CUSTOM ||
                                s.next_type == ReminderType::SADHANA) &&
                               s.next_label[0];
        home_fit_text(use_label ? s.next_label : home_type_name(s.next_type), HOME_TEXT_X, HOME_LINE1_BASELINE,
                      HOME_TEXT_W, pill_col(0xFFFFFF));
        char when[24];
        home_when_text(s.now, s.next_due, when, sizeof(when));
        home_fit_text(when, HOME_TEXT_X, HOME_LINE2_BASELINE, HOME_TEXT_W, pill_col(home_accent(s.next_type)));
    }
    screen.unloadFont();

    // Error badge (amber "Exx" at the top) and 5 s error toast (over the reminder pill).
    const uint8_t badge = errors_top_badge();
    {
        static uint8_t toast_code = 0;
        static int64_t toast_until_us = 0;
        const uint8_t fresh = errors_take_toast();
        const int64_t now_us = esp_timer_get_time();
        if (fresh)
        {
            toast_code = fresh;
            toast_until_us = now_us + static_cast<int64_t>(tune_u(TuneId::DISPLAY_TOAST_MS)) * 1000;
        }
        if (toast_code && now_us < toast_until_us)
        {
            const ErrInfo* info = errors_info(toast_code);
            char line1[24];
            std::snprintf(line1, sizeof(line1), "E%02u %s", toast_code, info ? info->title : "");
            screen.fillSmoothRoundRect(HOME_PILL_X, HOME_PILL_Y, HOME_PILL_W, HOME_PILL_H, HOME_PILL_H / 2,
                                       home_rgb(0x4A2A08));
            screen.loadFont(home_font_pill);
            screen.setTextSize(1);
            screen.setTextDatum(lgfx::textdatum_t::baseline_center);
            screen.setTextColor(home_rgb(0xFFC069));
            screen.drawString(line1, 120, HOME_LINE1_BASELINE);
            screen.setTextColor(TFT_WHITE);
            screen.drawString(info ? info->action : "", 120, HOME_LINE2_BASELINE);
            screen.unloadFont();
        }
        else
        {
            toast_code = 0;
        }
    }
    if (badge)
    {
        char text[8];
        std::snprintf(text, sizeof(text), "E%02u", badge);
        screen.fillSmoothRoundRect(120 - 24, 18, 48, 24, 12, home_rgb(0xF2A65A));
        screen.loadFont(home_font_pill);
        screen.setTextSize(1);
        screen.setTextDatum(lgfx::textdatum_t::middle_center);
        screen.setTextColor(home_rgb(0x1A0E00));
        screen.drawString(text, 120, 30);
        screen.unloadFont();
    }

    // Do Not Disturb moon (moves left when an error badge holds the top centre).
    if (s.dnd)
    {
        const int mx = badge ? 80 : 120;
        screen.fillSmoothCircle(mx, 30, 8, TFT_WHITE);
        screen.fillSmoothCircle(mx + 5, 27, 8, home_rgb(0x041828));
    }

    /*
     * FR-CON-06: settings gear until the app has paired and sent settings
     * (setup pending). Top centre when free, otherwise to the right.
     */
    if (!onboarding_is_bound() || !configuration_storage_has_user_config())
    {
        const int gx = (badge || s.dnd) ? 160 : 120;
        const int gy = 30;
        const uint32_t gear = home_rgb(0x8FB0B8);
        for (int i = 0; i < 8; ++i)
        {
            const float a = static_cast<float>(i) * 0.785398f;   // 45 degree steps
            screen.fillSmoothCircle(gx + static_cast<int>(lroundf(8.0f * cosf(a))),
                                    gy + static_cast<int>(lroundf(8.0f * sinf(a))), 2, gear);
        }
        screen.fillSmoothCircle(gx, gy, 7, gear);
        screen.fillSmoothCircle(gx, gy, 3, home_rgb(0x041828));
    }

    draw_ota_full_screen_progress_arc();   // the island itself is drawn by present_screen_frame

    /*
     * Cross-fade Home when returning from a reminder, and also on the first
     * Home frame after the boot logo.  Periodic clock redraws remain direct
     * so the blinking separator and Action Log do not continuously animate.
     */
    const bool should_crossfade_to_home =
        normal_reminder_visible ||
        boot_transition_pending;

    present_screen_frame(should_crossfade_to_home);

    if (boot_transition_pending) display_asset_release(DisplayAsset::FROST_LOGO);   // shown only at boot
    normal_reminder_visible = false;
    boot_transition_pending = false;
}

void display_show_home_clock(time_t current_time)
{
    HomeScreenState s;
    s.now = current_time;
    s.ml = consumption_tracker_daily_consumed_ml();
    s.goal_ml = consumption_tracker_daily_goal_ml();
    s.almost_empty = consumption_tracker_bottle_almost_empty();
    s.water_known = scale_get_calibration().valid && s.goal_ml > 0;
    {
        static DayDot day[64];
        const std::size_t n = reminder_engine_today_dots(current_time, day, sizeof(day) / sizeof(day[0]));
        s.dot_count = static_cast<uint8_t>(std::min<std::size_t>(n, HomeScreenState::MAX_DOTS));   // earliest 24
        for (int i = 0; i < s.dot_count; ++i)
        {
            s.dot_type[i] = day[i].type;
            s.dot_done[i] = day[i].done;
        }
    }
    s.dnd = dnd_indicator_enabled;
    s.last_drink = reminder_engine_last_drink_today(current_time);
    s.missed = reminder_engine_hydration_missed_today(current_time);
    NextReminder next;
    if (reminder_engine_next(current_time, next))
    {
        s.has_next = true;
        s.next_type = next.type;
        s.next_due = next.due;
        std::snprintf(s.next_label, sizeof(s.next_label), "%s", next.label);
    }

    // Log the pill's reminder when it changes, so the schedule can be checked from the serial log.
    static time_t logged_due = -1;
    static int logged_type = -1;
    const int type_now = s.has_next ? static_cast<int>(s.next_type) : -2;
    if (s.next_due != logged_due || type_now != logged_type)
    {
        logged_due = s.next_due;
        logged_type = type_now;
        std::tm d = {};
        localtime_r(&s.next_due, &d);
        if (s.has_next)
            ESP_LOGI(TAG, "HOME next: %s %s%s%s %04d-%02d-%02d %02d:%02d", home_type_name(s.next_type),
                     s.next_label[0] ? "(" : "", s.next_label, s.next_label[0] ? ")" : "",
                     d.tm_year + 1900, d.tm_mon + 1, d.tm_mday, d.tm_hour, d.tm_min);
        else
            ESP_LOGI(TAG, "HOME next: none (all clear)");
    }
    display_show_home(s);
}

/* =========================================================
 * Good morning greeting (portal "Home screen" -> Good morning)
 *
 * Same timeline and numbers as the portal's drawMorning(): blue sky
 * gradient, a sun that rises (with glow and turning rays), two clouds that
 * drift in, then "Good morning" (DM Sans Bold 30), the live time (68) and
 * a line for the weekday (18) fading up. Drawn live, no image data.
 * t_ms = ms since the greeting started (8 s on the device).
 * ========================================================= */
namespace
{
struct Rgb { float r, g, b; };
constexpr Rgb MORNING_SKY_TOP = {0x1A, 0x66, 0xD1};
constexpr Rgb MORNING_SKY_BOTTOM = {0x4A, 0x9B, 0xE8};
constexpr Rgb MORNING_SUN = {0xFF, 0xD4, 0x5C};
constexpr Rgb MORNING_WHITE = {0xFF, 0xFF, 0xFF};
constexpr Rgb MORNING_LINE = {0xEA, 0xF5, 0xFF};

float m_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
float m_ease_out(float v) { const float k = 1.0f - m_clamp01(v); return 1.0f - k * k * k; }
Rgb m_mix(Rgb a, Rgb b, float k)
{
    return {std::round(a.r + (b.r - a.r) * k), std::round(a.g + (b.g - a.g) * k), std::round(a.b + (b.b - a.b) * k)};
}
uint16_t m_565(Rgb c)
{
    return lgfx::color565(static_cast<uint8_t>(c.r), static_cast<uint8_t>(c.g), static_cast<uint8_t>(c.b));
}
Rgb m_sky_at(float y)
{
    return m_mix(MORNING_SKY_TOP, MORNING_SKY_BOTTOM, std::max(0.0f, std::min(239.0f, y)) / 239.0f);
}

/* Flat cloud: a light-blue shade layer 3 px lower, then white. */
void m_cloud(float x, float y, float s)
{
    static constexpr float BLOBS[5][3] = {{-18, 2, 13}, {0, -6, 17}, {17, 0, 13}, {8, 5, 11}, {-6, 6, 11}};
    const uint16_t cols[2] = {home_rgb(0xCFE3F8), TFT_WHITE};
    const float dys[2] = {3.0f, 0.0f};
    for (int layer = 0; layer < 2; ++layer)
        for (const auto& b : BLOBS)
            screen.fillSmoothCircle(static_cast<int32_t>(std::lround(x + b[0] * s)),
                                    static_cast<int32_t>(std::lround(y + b[1] * s + dys[layer])),
                                    static_cast<int32_t>(std::lround(b[2] * s)), cols[layer]);
}

/* Weekday line, index = tm_wday (Sunday first), same as the portal. */
const char* const MORNING_LINES[7] = {"Easy start today", "Fresh week ahead", "First sip first", "Keep it steady",
                                      "Small sips add up", "Finish strong", "Slow and easy"};
}  // namespace

void display_show_morning_greeting(time_t now, uint32_t t_ms)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }
    const float t = static_cast<float>(t_ms);
    const float rise = m_ease_out(t / 1400.0f);
    const float hold = std::max(0.0f, t - 1400.0f) / 1000.0f;
    const float sun_y = 104.0f - 54.0f * rise;
    const float sun_r = 16.0f + 2.0f * rise + (t > 1400.0f ? std::sin(hold * static_cast<float>(M_PI)) * 1.2f : 0.0f);
    const float ray_len = 9.0f * m_ease_out((t - 300.0f) / 1200.0f);
    const float ray_rot = t / 1000.0f * 0.35f;
    const float cloud_a = -60.0f + 124.0f * m_ease_out(t / 1800.0f) + std::max(0.0f, t - 1800.0f) / 1000.0f * 2.2f;
    const float cloud_b = 300.0f - 126.0f * m_ease_out((t - 200.0f) / 1800.0f) - std::max(0.0f, t - 2000.0f) / 1000.0f * 1.6f;
    const float k_title = m_ease_out((t - 600.0f) / 700.0f);
    const float k_time = m_ease_out((t - 800.0f) / 700.0f);
    const float k_line = m_ease_out((t - 1000.0f) / 700.0f);

    // Sky: one line per row.
    for (int y = 0; y < DISPLAY_HEIGHT; ++y)
    {
        screen.drawFastHLine(0, y, DISPLAY_WIDTH, m_565(m_sky_at(static_cast<float>(y))));
    }

    // Sun: two glow rings, rays, then the disc.
    const Rgb sky = m_sky_at(sun_y);
    const int32_t sy = static_cast<int32_t>(std::lround(sun_y));
    screen.fillSmoothCircle(120, sy, static_cast<int32_t>(std::lround(sun_r + 12.0f)), m_565(m_mix(sky, MORNING_SUN, 0.18f)));
    screen.fillSmoothCircle(120, sy, static_cast<int32_t>(std::lround(sun_r + 6.0f)), m_565(m_mix(sky, MORNING_SUN, 0.38f)));
    if (ray_len > 0.5f)
    {
        const uint16_t ray = home_rgb(0xFFE58A);
        const float r0 = sun_r + 10.0f;
        for (int i = 0; i < 8; ++i)
        {
            const float a = ray_rot + i * static_cast<float>(M_PI) / 4.0f;
            screen.drawWideLine(120.0f + std::cos(a) * r0, sun_y + std::sin(a) * r0,
                                120.0f + std::cos(a) * (r0 + ray_len), sun_y + std::sin(a) * (r0 + ray_len), 2.0f, ray);
        }
    }
    screen.fillSmoothCircle(120, sy, static_cast<int32_t>(std::lround(sun_r)), home_rgb(0xFFD45C));

    m_cloud(cloud_a, 72.0f, 1.0f);
    m_cloud(cloud_b, 60.0f, 0.8f);

    // Text fades up from the sky colour behind it. Baseline = canvas "middle" + (ascent - descent) / 2.
    screen.setTextSize(1);
    screen.setTextDatum(lgfx::textdatum_t::baseline_center);
    if (k_title > 0.04f)
    {
        screen.loadFont(home_font_title);
        screen.setTextColor(m_565(m_mix(m_sky_at(110), MORNING_WHITE, k_title)));
        screen.drawString("Good morning", 120, static_cast<int32_t>(std::lround(110.0f + 10.0f * (1.0f - k_title))) + 10);
        screen.unloadFont();
    }
    std::tm tm_now = {};
    localtime_r(&now, &tm_now);
    if (k_time > 0.04f)
    {
        char text[8];
        std::snprintf(text, sizeof(text), (tm_now.tm_sec % 2) ? "%02d.%02d" : "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        screen.loadFont(home_font_time);
        screen.setTextColor(m_565(m_mix(m_sky_at(155), MORNING_WHITE, k_time)));
        screen.drawString(text, 120, static_cast<int32_t>(std::lround(158.0f + 10.0f * (1.0f - k_time))) + 23);
        screen.unloadFont();
    }
    if (k_line > 0.04f)
    {
        screen.loadFont(home_font_pill);
        home_fit_text(MORNING_LINES[tm_now.tm_wday % 7], 120,
                      static_cast<int32_t>(std::lround(196.0f + 8.0f * (1.0f - k_line))) + 6, 160,
                      m_565(m_mix(m_sky_at(196), MORNING_LINE, k_line)));
        screen.unloadFont();
    }

    // Round screen: black outside the circle (the panel hides it; keeps the mirror tidy).
    screen.fillArc(120, 120, 120, 170, 0.0f, 360.0f, TFT_BLACK);

    draw_ota_full_screen_progress_arc();   // the island itself is drawn by present_screen_frame
    present_screen_frame(false);
    normal_reminder_visible = false;
    boot_transition_pending = false;
}

/* =========================================================
 * Bottle calibration full-screen wizard
 * ========================================================= */

/*
 * Draw one calibration text block using font_regular while keeping it inside
 * the usable area of the circular GC9A01 display.
 *
 * The text is wrapped on word boundaries and limited to two lines.  Each
 * block has its own maximum width because the circle is narrower near the
 * top and bottom.
 */
static void draw_calibration_text_block(
    const char* text,
    int16_t center_y,
    uint16_t maximum_width,
    uint16_t color
)
{
    if (text == nullptr || text[0] == '\0')
    {
        return;
    }

    static constexpr size_t BUFFER_SIZE = 96;
    static constexpr int MAX_LINES = 2;

    char source[BUFFER_SIZE] = {};
    char lines[MAX_LINES][BUFFER_SIZE] = {};

    /* Copy with an explicit bound to avoid format-truncation warnings. */
    const size_t source_length = std::strlen(text);
    const size_t source_copy_length =
        source_length < (BUFFER_SIZE - 1)
            ? source_length
            : (BUFFER_SIZE - 1);

    std::memcpy(source, text, source_copy_length);
    source[source_copy_length] = '\0';

    int line_count = 0;
    char* save_pointer = nullptr;
    char* word = strtok_r(source, " ", &save_pointer);

    while (word != nullptr && line_count < MAX_LINES)
    {
        char candidate[BUFFER_SIZE] = {};

        const size_t current_length =
            std::strlen(lines[line_count]);
        const size_t word_length = std::strlen(word);

        size_t candidate_length = 0;

        if (current_length > 0)
        {
            const size_t first_copy =
                current_length < (BUFFER_SIZE - 1)
                    ? current_length
                    : (BUFFER_SIZE - 1);

            std::memcpy(
                candidate,
                lines[line_count],
                first_copy
            );

            candidate_length = first_copy;

            if (candidate_length < (BUFFER_SIZE - 1))
            {
                candidate[candidate_length++] = ' ';
            }
        }

        if (candidate_length < (BUFFER_SIZE - 1))
        {
            const size_t available =
                (BUFFER_SIZE - 1) - candidate_length;
            const size_t word_copy =
                word_length < available
                    ? word_length
                    : available;

            std::memcpy(
                candidate + candidate_length,
                word,
                word_copy
            );

            candidate_length += word_copy;
        }

        candidate[candidate_length] = '\0';

        if (
            screen.textWidth(candidate) <=
            static_cast<int32_t>(maximum_width)
        )
        {
            const size_t copy_length =
                candidate_length < (BUFFER_SIZE - 1)
                    ? candidate_length
                    : (BUFFER_SIZE - 1);

            std::memcpy(
                lines[line_count],
                candidate,
                copy_length
            );

            lines[line_count][copy_length] = '\0';
        }
        else if (lines[line_count][0] == '\0')
        {
            /*
             * A single word is wider than the safe area. Keep it visible by
             * shortening it rather than allowing it to cross the circle.
             */
            const size_t copy_length =
                word_length < (BUFFER_SIZE - 1)
                    ? word_length
                    : (BUFFER_SIZE - 1);

            std::memcpy(
                lines[line_count],
                word,
                copy_length
            );

            lines[line_count][copy_length] = '\0';

            while (
                std::strlen(lines[line_count]) > 1 &&
                screen.textWidth(lines[line_count]) >
                    static_cast<int32_t>(maximum_width)
            )
            {
                lines[line_count][
                    std::strlen(lines[line_count]) - 1
                ] = '\0';
            }

            ++line_count;
        }
        else
        {
            ++line_count;

            if (line_count < MAX_LINES)
            {
                const size_t copy_length =
                    word_length < (BUFFER_SIZE - 1)
                        ? word_length
                        : (BUFFER_SIZE - 1);

                std::memcpy(
                    lines[line_count],
                    word,
                    copy_length
                );

                lines[line_count][copy_length] = '\0';
            }
        }

        word = strtok_r(nullptr, " ", &save_pointer);
    }

    if (
        line_count < MAX_LINES &&
        lines[line_count][0] != '\0'
    )
    {
        ++line_count;
    }

    if (line_count <= 0)
    {
        return;
    }

    int16_t line_height =
        static_cast<int16_t>(screen.fontHeight());

    if (line_height <= 0)
    {
        line_height = 18;
    }

    const int16_t line_spacing = line_height + 2;
    const int16_t first_y =
        center_y -
        static_cast<int16_t>(
            ((line_count - 1) * line_spacing) / 2
        );

    screen.setTextDatum(
        lgfx::textdatum_t::middle_center
    );

    screen.setTextColor(color);
    screen.setTextSize(1);

    for (int index = 0; index < line_count; ++index)
    {
        screen.drawString(
            lines[index],
            DISPLAY_WIDTH / 2,
            first_y + index * line_spacing
        );
    }
}

static void draw_calibration_screen(
    const char* heading,
    const char* line1,
    const char* line2
)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }

    screen.fillSprite(TFT_BLACK);

    /*
     * Keep font_regular, but wrap each block within a width that is safe for
     * its vertical position on the circular display.
     */
    screen.loadFont(font_regular);
    screen.setTextSize(1);

    draw_calibration_text_block(
        heading != nullptr ? heading : "",
        50,
        145,
        TFT_CYAN
    );

    draw_calibration_text_block(
        line1 != nullptr ? line1 : "",
        108,
        180,
        TFT_WHITE
    );

    draw_calibration_text_block(
        line2 != nullptr ? line2 : "",
        168,
        160,
        TFT_WHITE
    );

    screen.unloadFont();

    screen.drawCircle(
        DISPLAY_WIDTH / 2,
        DISPLAY_HEIGHT / 2,
        112,
        ACTION_LOG_MUTED_COLOR
    );

    const bool island_drawn = island_begin();
    display.startWrite();
    screen.pushSprite(0, 0);
    display.endWrite();
    display_mirror_frame_presented();
    island_end(island_drawn);
}

void display_show_calibration_remove_bottle()
{
    draw_calibration_screen(
        "SCALING",
        "REMOVE BOTTLE",
        "Preparing to tune "
    );
}

void display_show_calibration_place_empty()
{
    draw_calibration_screen(
        "SCALING",
        "place empty bottle",
        "Keep it on the dock"
    );
}

void display_show_calibration_fill_bottle()
{
    draw_calibration_screen(
        "SCALING",
        "Remove bottle & fill",
        "it completely"
    );
}

void display_show_calibration_place_full()
{
    draw_calibration_screen(
        "SCALING",
        "Place full bottle",
        "on the dock"
    );
}

void display_show_calibration_measuring(
    const char* title,
    const char* subtitle
)
{
    draw_calibration_screen(
        "TUNING",
        title,
        subtitle
    );
}

void display_show_calibration_complete(float capacity_ml)
{
    char capacity[48] = {};

    std::snprintf(
        capacity,
        sizeof(capacity),
        "Got_it:%.0f_ml",
        capacity_ml
    );

    draw_calibration_screen(
        "COMPLETE",
        capacity,
        "Tracking is ready"
    );
}

void display_show_calibration_error(const char* message)
{
    draw_calibration_screen(
        "SCALING",
        "ERROR",
        message != nullptr ? message : "Try again"
    );
}


/* =========================================================
 * Separate hydration consumption screen
 * ========================================================= */

void display_show_consumption_screen(
    uint32_t consumed_ml,
    uint32_t daily_consumed_ml,
    uint32_t daily_goal_ml
)
{
    if (!display_ready || !sprite_ready)
    {
        return;
    }

    /*
     * Draw the dedicated 240 x 240 consumption background first.
     * (zlib in flash, inflated once into PSRAM: display_assets.cpp)
     */
    screen.setSwapBytes(true);

    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, DisplayAsset::HYDRATION_CONSUMPTION);

    char consumed_text[24] = {};
    char today_text[40] = {};

    std::snprintf(
        consumed_text,
        sizeof(consumed_text),
        "%lu ml",
        static_cast<unsigned long>(consumed_ml)
    );

    const double daily_consumed_l =
        static_cast<double>(daily_consumed_ml) / 1000.0;

    const double daily_goal_l =
        static_cast<double>(daily_goal_ml) / 1000.0;

    std::snprintf(
        today_text,
        sizeof(today_text),
        "%.1f / %.1f L",
        daily_consumed_l,
        daily_goal_l
    );

    /*
     * Consumption screen layout is intentionally hard-coded so it does not
     * depend on JSON styling or reminder configuration.
     */
    
    static constexpr int16_t CONSUMED_VALUE_X = 84;
    static constexpr int16_t CONSUMED_VALUE_Y = 142;
    
    static constexpr int16_t TODAY_VALUE_X = 94;
    static constexpr int16_t TODAY_VALUE_Y = 94   ;

    
    static constexpr uint16_t CONSUMED_VALUE_COLOR = 65535; // Cyan-blue
        // White
    static constexpr uint16_t TODAY_VALUE_COLOR = 65535;    // Yellow

    screen.loadFont(font_regular);
    screen.setTextDatum(lgfx::textdatum_t::middle_center);
    screen.setTextSize(1);

    /* Transparent text keeps the background image visible. */
   

    screen.setTextColor(CONSUMED_VALUE_COLOR);
    screen.drawString(
        consumed_text,
        CONSUMED_VALUE_X,
        CONSUMED_VALUE_Y
    );

    screen.setTextColor(TODAY_VALUE_COLOR);
    screen.drawString(
        today_text,
        TODAY_VALUE_X,
        TODAY_VALUE_Y
    );

    screen.unloadFont();

    present_screen_frame(false);
    normal_reminder_visible = false;
}

/* =========================================================
 * Temporary Chakra habit (Frost_Spiritual)
 *
 * Raj's chakra artwork full screen, a breathing ring at the edge (fills clockwise in green
 * on the inhale, empties in blue on the exhale, white knob at its end) and 7 progress dots at
 * the top (on Sahasrara each dot is 3 breaths). Preview: /mnt/project-files/chakra/.
 * ========================================================= */

namespace
{
constexpr DisplayAsset CHAKRA_ASSETS[CHAKRA_COUNT] = {
    DisplayAsset::CHAKRA_MULADHARA, DisplayAsset::CHAKRA_SVADHISTHANA, DisplayAsset::CHAKRA_MANIPURA,
    DisplayAsset::CHAKRA_ANAHATA,   DisplayAsset::CHAKRA_VISHUDDHA,    DisplayAsset::CHAKRA_AJNA,
    DisplayAsset::CHAKRA_SAHASRARA,
};
int chakra_shown = -1;
bool chakra_intro_loaded = false;

/* Sadhana pictures, in the order of SADHANA_PICTURE_NAMES (reminder_types.hpp). */
constexpr DisplayAsset SADHANA_PICTURE_ASSETS[SADHANA_PICTURE_COUNT] = {
    DisplayAsset::CHAKRA_MULADHARA, DisplayAsset::CHAKRA_SVADHISTHANA, DisplayAsset::CHAKRA_MANIPURA,
    DisplayAsset::CHAKRA_ANAHATA,   DisplayAsset::CHAKRA_VISHUDDHA,    DisplayAsset::CHAKRA_AJNA,
    DisplayAsset::CHAKRA_SAHASRARA, DisplayAsset::CHAKRA_INTRO,
};
int sadhana_shown = -1;   // SADHANA_PICTURE_ASSETS index on screen, -1 = none

/* a and b blended, k of 32 parts b (RGB565, any byte order as long as both match). */
inline uint16_t blend565(uint16_t a, uint16_t b, uint32_t k)
{
    const uint32_t fa = (a | (static_cast<uint32_t>(a) << 16)) & 0x07E0F81FU;
    const uint32_t fb = (b | (static_cast<uint32_t>(b) << 16)) & 0x07E0F81FU;
    const uint32_t r = ((fa * (32U - k) + fb * k) >> 5) & 0x07E0F81FU;
    return static_cast<uint16_t>(r | (r >> 16));
}

/* Arc clockwise from 12 o'clock over `sweep` degrees (LovyanGFX: 0 deg = 3 o'clock, clockwise). */
void chakra_arc(float r0, float r1, float sweep, uint16_t colour)
{
    if (sweep <= 0.5f) return;
    if (sweep >= 359.5f)
    {
        screen.fillArc(120, 120, r0, r1, 0.0f, 360.0f, colour);
        return;
    }
    const float a0 = 270.0f, a1 = 270.0f + sweep;
    if (a1 <= 360.0f)
    {
        screen.fillArc(120, 120, r0, r1, a0, a1, colour);
    }
    else
    {
        screen.fillArc(120, 120, r0, r1, a0, 360.0f, colour);
        if (a1 - 360.0f > 0.5f) screen.fillArc(120, 120, r0, r1, 0.0f, a1 - 360.0f, colour);
    }
}
}  // namespace

namespace
{
const char* const CHAKRA_NAMES[CHAKRA_COUNT] = {"MULADHARA", "SVADHISTHANA", "MANIPURA", "ANAHATA",
                                                "VISHUDDHA", "AJNA",          "SAHASRARA"};
const char* const CHAKRA_MANTRAS[CHAKRA_COUNT] = {"LAM", "VAM", "RAM", "YAM", "HAM", "OM", "OM"};
constexpr float CHAKRA_RING_R = 114.0f, CHAKRA_DOT_R = 103.0f;
constexpr int CHAKRA_NAME_BASE = 42, CHAKRA_MANTRA_BASE = 216;
constexpr int SADHANA_DAY_BASE = 27;   // "DAY 3 / 40" where the Chakra screen has its dots

/* Spaced capitals, centred; the spacing shrinks (2 -> 0 px) until the word fits max_w. Font loaded. */
void chakra_spaced(const char* s, int cx, int baseline, uint16_t colour, int max_w = 128)
{
    const int n = static_cast<int>(std::strlen(s));
    int sp = 2;
    while (sp > 0 && screen.textWidth(s) + sp * (n - 1) > max_w) --sp;
    int x = cx - (screen.textWidth(s) + sp * (n - 1)) / 2;
    const int ascent = font_ascent();
    text_fit_note(s, x, baseline - ascent, screen.textWidth(s) + sp * (n - 1),
                  std::max(ascent, static_cast<int>(screen.fontHeight())));
    screen.setTextColor(colour);
    char one[2] = {0, 0};
    for (int i = 0; i < n; ++i)
    {
        one[0] = s[i];
        screen.drawString(one, x, baseline);
        x += screen.textWidth(one) + sp;
    }
}

/*
 * Sadhana island: a small black pill at the bottom (the action-log island's look), one or two
 * short lines of font_small, so the text never sits on the picture itself. The pill is as wide
 * as its text; tools/text_fit_check.py keeps every Sadhana text short enough to fit the circle.
 */
void sadhana_island(const char* line1, const char* line2, uint16_t colour1)
{
    draw_text_island(line1, line2, colour1);
}

void chakra_ring_track()
{
    screen.fillArc(120, 120, CHAKRA_RING_R - 1.5f, CHAKRA_RING_R + 1.5f, 0.0f, 360.0f, home_rgb(0x1E3E54));
}
}  // namespace

namespace
{
/* The intro picture full screen; fade > 0 cross-fades it into `target` (its asset stays loaded). */
void show_intro_fading_to(DisplayAsset target, float fade)
{
    fade = std::max(0.0f, std::min(1.0f, fade));
    chakra_intro_loaded = true;

    screen.setSwapBytes(true);
    const uint16_t* intro = display_asset(DisplayAsset::CHAKRA_INTRO);
    const uint32_t k = static_cast<uint32_t>(std::lround(fade * 32.0f));
    const uint16_t* first = k ? display_asset(target) : nullptr;
    if (!intro)
    {
        if (first) screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, first);
        else screen.fillScreen(TFT_BLACK);
    }
    else if (!first)
    {
        screen.pushImage(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, intro);
    }
    else
    {
        // Cross-fade into Muladhara, a row at a time.
        uint16_t row[DISPLAY_WIDTH];
        for (int y = 0; y < DISPLAY_HEIGHT; ++y)
        {
            const uint16_t* a = intro + y * DISPLAY_WIDTH;
            const uint16_t* b = first + y * DISPLAY_WIDTH;
            for (int x = 0; x < DISPLAY_WIDTH; ++x) row[x] = blend565(a[x], b[x], k);
            screen.pushImage(0, y, DISPLAY_WIDTH, 1, row);
        }
    }
    present_screen_frame(false);
    normal_reminder_visible = true;
}
}  // namespace

void display_show_chakra_intro(float fade)
{
    if (!display_ready || !sprite_ready) return;
    if (!chakra_intro_loaded) ESP_LOGI(TAG, "Chakra intro");
    if (fade > 0.0f) chakra_shown = 0;   // Muladhara stays loaded for its breaths
    show_intro_fading_to(CHAKRA_ASSETS[0], fade);
}

void display_show_sadhana_intro(int picture, float fade)
{
    if (!display_ready || !sprite_ready) return;
    picture = std::max(0, std::min(SADHANA_PICTURE_COUNT - 1, picture));
    if (!chakra_intro_loaded) ESP_LOGI(TAG, "Sadhana intro, then picture %d", picture);
    if (fade > 0.0f) sadhana_shown = picture;   // stays loaded for the session
    show_intro_fading_to(SADHANA_PICTURE_ASSETS[picture], fade);
}

void display_show_chakra(int chakra, int breath, int total, bool inhale, float p)
{
    if (!display_ready || !sprite_ready) return;
    if (chakra_intro_loaded)
    {
        display_asset_release(DisplayAsset::CHAKRA_INTRO);
        chakra_intro_loaded = false;
    }
    chakra = std::max(0, std::min(CHAKRA_COUNT - 1, chakra));
    p = std::max(0.0f, std::min(1.0f, p));

    if (chakra_shown >= 0 && chakra_shown != chakra) display_asset_release(CHAKRA_ASSETS[chakra_shown]);
    if (chakra_shown != chakra) ESP_LOGI(TAG, "Chakra %d of %d", chakra + 1, CHAKRA_COUNT);
    chakra_shown = chakra;

    // The picture is the symbol only (80 %), so the name, mantra, dots and ring have clear space round it.
    screen.setSwapBytes(true);
    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, CHAKRA_ASSETS[chakra]);

    // Breathing ring: track, then the breath arc and its knob.
    chakra_ring_track();
    const float sweep = inhale ? 360.0f * p : 360.0f * (1.0f - p);
    chakra_arc(CHAKRA_RING_R - 2.5f, CHAKRA_RING_R + 2.5f, sweep, home_rgb(inhale ? 0x5DCAA5 : 0x29ABE2));
    const float a = static_cast<float>(M_PI) * (-0.5f + sweep / 180.0f);
    screen.fillSmoothCircle(std::lround(120.0f + CHAKRA_RING_R * std::cos(a)),
                            std::lround(120.0f + CHAKRA_RING_R * std::sin(a)), 4, TFT_WHITE);

    // Progress: 7 dots at the top, above the name; green = done, white = now (the chakra, of 7).
    const int per = std::max(1, total / 7);
    const int done = breath / per;
    constexpr float STEP = 8.5f / CHAKRA_DOT_R;
    for (int k = 0; k < 7; ++k)
    {
        const float d = static_cast<float>(-M_PI / 2) + (k - 3) * STEP;
        const uint16_t c = k < done ? home_rgb(0x5DCAA5) : k == done ? TFT_WHITE : home_rgb(0x1E3E54);
        screen.fillSmoothCircle(std::lround(120.0f + CHAKRA_DOT_R * std::cos(d)),
                                std::lround(120.0f + CHAKRA_DOT_R * std::sin(d)), 2, c);
    }

    // Name above the symbol, mantra below it.
    screen.setTextSize(1);
    screen.setTextDatum(lgfx::textdatum_t::baseline_left);
    screen.loadFont(font_small);
    chakra_spaced(CHAKRA_NAMES[chakra], 120, CHAKRA_NAME_BASE, home_rgb(0x5DCAA5), 140);   // SVADHISTHANA is 138 px
    screen.unloadFont();
    screen.loadFont(home_font_pill);
    const int wm = screen.textWidth(CHAKRA_MANTRAS[chakra]);
    screen.setTextColor(TFT_WHITE);
    screen.drawString(CHAKRA_MANTRAS[chakra], 120 - wm / 2, CHAKRA_MANTRA_BASE);
    screen.unloadFont();

    present_screen_frame(false);
    normal_reminder_visible = true;   // Home cross-fades in after the session
}

void display_show_chakra_rest(int next_chakra, uint32_t left_ms, uint32_t rest_ms)
{
    if (!display_ready || !sprite_ready) return;
    next_chakra = std::max(0, std::min(CHAKRA_COUNT - 1, next_chakra));
    if (chakra_shown >= 0) display_asset_release(CHAKRA_ASSETS[chakra_shown]);   // the next one loads after
    if (chakra_shown != -2) ESP_LOGI(TAG, "Chakra rest, next %d of %d", next_chakra + 1, CHAKRA_COUNT);
    chakra_shown = -2;   // rest

    screen.fillScreen(TFT_BLACK);
    screen.fillSmoothCircle(120, 120, 120, home_rgb(0x07192A));
    chakra_ring_track();
    const float left = rest_ms ? std::min(1.0f, static_cast<float>(left_ms) / static_cast<float>(rest_ms)) : 0.0f;
    chakra_arc(CHAKRA_RING_R - 2.0f, CHAKRA_RING_R + 2.0f, 360.0f * left, home_rgb(0x8FB0B8));   // empties slowly

    screen.setTextSize(1);
    screen.setTextDatum(lgfx::textdatum_t::baseline_center);
    screen.loadFont(font_regular);
    screen.setTextColor(TFT_WHITE);
    screen.drawString("Rest", 120, 78);
    screen.unloadFont();
    const uint32_t s = std::min<uint32_t>((left_ms + 999) / 1000, 5999);
    char t[16];
    std::snprintf(t, sizeof(t), "%u:%02u", static_cast<unsigned>(s / 60), static_cast<unsigned>(s % 60));
    screen.loadFont(home_font_clock);
    screen.drawString(t, 120, 150);
    screen.unloadFont();
    screen.setTextDatum(lgfx::textdatum_t::baseline_left);
    screen.loadFont(font_small);
    chakra_spaced("NEXT", 120, 180, home_rgb(0x8FB0B8));
    chakra_spaced(CHAKRA_NAMES[next_chakra], 120, 198, home_rgb(0x5DCAA5), 150);
    screen.unloadFont();

    present_screen_frame(false);
    normal_reminder_visible = true;
}

/*
 * Sadhana session (docs/SADHANA.md, docs/DISPLAY_TEXT_RULES.md): the chosen picture, a lavender
 * ring that fills over the session, "DAY 3/40" at the top, the label above the symbol, and the
 * rest in the bottom island: the repetition count, or the short ready / paused text.
 */
void display_show_sadhana(int picture, const char* label, int day, int streak_days, int count, int total, float p,
                          const char* note1, const char* note2)
{
    if (!display_ready || !sprite_ready) return;
    picture = std::max(0, std::min(SADHANA_PICTURE_COUNT - 1, picture));
    p = std::max(0.0f, std::min(1.0f, p));
    const DisplayAsset asset = SADHANA_PICTURE_ASSETS[picture];
    if (sadhana_shown >= 0 && sadhana_shown != picture) display_asset_release(SADHANA_PICTURE_ASSETS[sadhana_shown]);
    if (chakra_intro_loaded && asset != DisplayAsset::CHAKRA_INTRO)
    {
        display_asset_release(DisplayAsset::CHAKRA_INTRO);
        chakra_intro_loaded = false;
    }
    if (sadhana_shown != picture) ESP_LOGI(TAG, "Sadhana screen: picture %d", picture);
    sadhana_shown = picture;

    screen.setSwapBytes(true);
    push_asset(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, asset);

    // Session ring: fills clockwise from 12 o'clock, knob at its end.
    chakra_ring_track();
    const float sweep = 360.0f * p;
    chakra_arc(CHAKRA_RING_R - 2.5f, CHAKRA_RING_R + 2.5f, sweep, home_rgb(0xB49CF2));
    const float a = static_cast<float>(M_PI) * (-0.5f + sweep / 180.0f);
    screen.fillSmoothCircle(std::lround(120.0f + CHAKRA_RING_R * std::cos(a)),
                            std::lround(120.0f + CHAKRA_RING_R * std::sin(a)), 4, TFT_WHITE);

    screen.setTextSize(1);
    screen.setTextDatum(lgfx::textdatum_t::baseline_left);
    screen.loadFont(font_small);
    char text[REMINDER_LABEL_LENGTH];
    // "DAY 3/40" at the top, where the round screen is narrow (92 px): "3/40" alone if that is too wide.
    // The missed days go in the island on the ready screen, not here.
    constexpr int DAY_MAX_W = 92;
    if (streak_days > 0) std::snprintf(text, sizeof(text), "DAY %d/%d", std::max(1, day), streak_days);
    else std::snprintf(text, sizeof(text), "DAY %d", std::max(1, day));
    if (screen.textWidth(text) > DAY_MAX_W && streak_days > 0)
        std::snprintf(text, sizeof(text), "%d/%d", std::max(1, day), streak_days);
    chakra_spaced(text, 120, SADHANA_DAY_BASE, home_rgb(0x8FB0B8), DAY_MAX_W);
    // Label in spaced capitals, like the chakra names.
    std::size_t n = 0;
    for (const char* c = label ? label : ""; *c && n + 1 < sizeof(text); ++c)
        text[n++] = static_cast<char>((*c >= 'a' && *c <= 'z') ? *c - 32 : *c);
    text[n] = '\0';
    // Too wide for the circle at this height: shorten it with "...".
    constexpr int LABEL_MAX_W = 140;
    if (screen.textWidth(text) > LABEL_MAX_W)
    {
        while (n > 1 && screen.textWidth(text) + screen.textWidth("...") > LABEL_MAX_W)
        {
            text[--n] = '\0';
        }
        while (n > 0 && text[n - 1] == ' ') text[--n] = '\0';
        std::snprintf(text + n, sizeof(text) - n, "...");
    }
    chakra_spaced(text, 120, CHAKRA_NAME_BASE + 4, home_rgb(0xB49CF2), LABEL_MAX_W);
    screen.unloadFont();

    // Bottom island: the ready / paused text ("Lift to begin", "4 missed"), else the count "27 / 108".
    if (note1 != nullptr) sadhana_island(note1, note2, TFT_WHITE);
    else
    {
        std::snprintf(text, sizeof(text), "%d / %d", std::max(0, count), std::max(1, total));
        sadhana_island(text, nullptr, TFT_WHITE);
    }

    present_screen_frame(false);
    normal_reminder_visible = true;
}

void display_chakra_end()
{
    for (const DisplayAsset a : CHAKRA_ASSETS) display_asset_release(a);
    display_asset_release(DisplayAsset::CHAKRA_INTRO);
    chakra_intro_loaded = false;
    chakra_shown = -1;
    sadhana_shown = -1;
}
