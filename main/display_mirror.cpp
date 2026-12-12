#include "display_mirror.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

#include "aura_live.hpp"   // aura_live_crc32 (zlib-compatible CRC-32)

namespace
{
static const char* TAG = "FROST_MIRROR";

static constexpr uint32_t LEASE_MS = 30000;      // stream stops 30 s after the last ON
static constexpr uint32_t KEYFRAME_MS = 3000;    // resend an unchanged frame this often
static constexpr uint32_t SETTLE_MS = 250;       // screen counts as still after this long
static constexpr size_t CHUNK = 144;             // bytes per D line -> 192 base64 chars

static const uint16_t* source = nullptr;
static int src_w = 0;
static int src_h = 0;

static uint16_t* snap = nullptr;     // downscaled logical RGB565
static uint8_t* packed = nullptr;    // PackBits output
static size_t packed_cap = 0;
static TaskHandle_t task = nullptr;

static std::atomic<uint32_t> lease_until{0};     // 0 = off
static std::atomic<uint32_t> interval_ms{250};
static std::atomic<int> scale{2};
static std::atomic<bool> busy{false};            // snap buffer owned by the encoder
static std::atomic<bool> dirty{false};           // a frame was shown but not captured
static std::atomic<bool> snap_request{false};
static std::atomic<uint32_t> last_present_ms{0};
static std::atomic<uint32_t> last_capture_ms{0};

static int out_w = 120;
static int out_h = 120;
static uint32_t seq = 0;

static uint32_t now_ms()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

static bool streaming()
{
    return lease_until.load() != 0;
}

static inline uint16_t logical(uint16_t stored)
{
    return static_cast<uint16_t>((stored >> 8) | (stored << 8));
}

/* Average each scale x scale block of the sprite into one logical RGB565 pixel. */
static void capture()
{
    const int s = scale.load();
    out_w = src_w / s;
    out_h = src_h / s;
    const int n = s * s;
    uint16_t* dst = snap;
    for (int y = 0; y < out_h; ++y)
    {
        for (int x = 0; x < out_w; ++x)
        {
            uint32_t r = 0, g = 0, b = 0;
            for (int dy = 0; dy < s; ++dy)
            {
                const uint16_t* row = source + (y * s + dy) * src_w + x * s;
                for (int dx = 0; dx < s; ++dx)
                {
                    const uint16_t p = logical(row[dx]);
                    r += p >> 11;
                    g += (p >> 5) & 0x3F;
                    b += p & 0x1F;
                }
            }
            *dst++ = static_cast<uint16_t>(((r / n) << 11) | ((g / n) << 5) | (b / n));
        }
    }
}

/*
 * PackBits on 16-bit pixels: control byte c < 128 is followed by c + 1 literal
 * pixels; c >= 128 is followed by one pixel repeated c - 126 times (2..129).
 * Pixels are little-endian RGB565.
 */
static size_t pack(const uint16_t* px, size_t count)
{
    size_t o = 0;
    size_t i = 0;
    auto put = [&](uint16_t p) {
        packed[o++] = static_cast<uint8_t>(p & 0xFF);
        packed[o++] = static_cast<uint8_t>(p >> 8);
    };
    while (i < count)
    {
        size_t run = 1;
        while (i + run < count && run < 129 && px[i + run] == px[i])
        {
            ++run;
        }
        if (run >= 2)
        {
            packed[o++] = static_cast<uint8_t>(run + 126);
            put(px[i]);
            i += run;
            continue;
        }
        const size_t start = i;
        size_t lit = 0;
        while (i < count && lit < 128 && !(i + 1 < count && px[i + 1] == px[i]))
        {
            ++i;
            ++lit;
        }
        if (lit == 0)  // next pixel starts a run; let the run branch take it
        {
            continue;
        }
        packed[o++] = static_cast<uint8_t>(lit - 1);
        for (size_t k = 0; k < lit; ++k)
        {
            put(px[start + k]);
        }
    }
    return o;
}

static void emit(const char* text, size_t len)
{
    // One locked write per line keeps it whole between other tasks' log lines.
    fwrite(text, 1, len, stdout);
    fflush(stdout);
}

static void send_frame(size_t bytes, uint32_t crc)
{
    char line[256];
    ++seq;
    int n = std::snprintf(line, sizeof(line), "FMIR F %lu %d %d %u %08lx\n", static_cast<unsigned long>(seq),
                          out_w, out_h, static_cast<unsigned>(bytes), static_cast<unsigned long>(crc));
    emit(line, static_cast<size_t>(n));
    for (size_t off = 0; off < bytes; off += CHUNK)
    {
        const size_t len = (bytes - off < CHUNK) ? bytes - off : CHUNK;
        n = std::snprintf(line, sizeof(line), "FMIR D %lu %u ", static_cast<unsigned long>(seq),
                          static_cast<unsigned>(off));
        size_t b64 = 0;
        if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(line + n), sizeof(line) - n - 2, &b64,
                                  packed + off, len) != 0)
        {
            return;
        }
        n += static_cast<int>(b64);
        line[n++] = '\n';
        emit(line, static_cast<size_t>(n));
    }
    n = std::snprintf(line, sizeof(line), "FMIR E %lu\n", static_cast<unsigned long>(seq));
    emit(line, static_cast<size_t>(n));
}

static void mirror_task(void*)
{
    uint32_t last_crc = 0;
    uint32_t last_sent = 0;
    ESP_LOGI(TAG, "task running");
    for (;;)
    {
        const bool handed_over = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) > 0;
        const uint32_t now = now_ms();
        const uint32_t until = lease_until.load();
        if (until != 0 && static_cast<int32_t>(now - until) > 0)
        {
            lease_until.store(0);
            ESP_LOGI(TAG, "OFF (no renewal from the console)");
        }
        bool force = snap_request.exchange(false);
        if (!handed_over)
        {
            // Nothing captured by the display task: take a frame ourselves, but only
            // while the screen is still, so we never copy a half-drawn sprite.
            const bool settled = static_cast<int32_t>(now - last_present_ms.load()) > static_cast<int32_t>(SETTLE_MS);
            const bool want = force ||
                (streaming() && settled &&
                 (dirty.load() || static_cast<int32_t>(now - last_sent) > static_cast<int32_t>(KEYFRAME_MS)));
            if (!want)
            {
                continue;
            }
            bool expected = false;
            if (!busy.compare_exchange_strong(expected, true))
            {
                continue;
            }
            dirty.store(false);
            last_capture_ms.store(now);
            capture();
        }
        if (static_cast<int32_t>(now - last_sent) > static_cast<int32_t>(KEYFRAME_MS))
        {
            force = true;
        }
        const size_t bytes = pack(snap, static_cast<size_t>(out_w) * out_h);
        const uint32_t crc = aura_live_crc32(packed, bytes, 0);
        if (force || crc != last_crc)
        {
            send_frame(bytes, crc);
            if (seq == 1 || seq % 50 == 0)
            {
                ESP_LOGI(TAG, "frame %lu: %dx%d, %u bytes", static_cast<unsigned long>(seq), out_w, out_h,
                         static_cast<unsigned>(bytes));
            }
            last_crc = crc;
            last_sent = now_ms();
        }
        busy.store(false);
    }
}

static bool ensure_ready()
{
    if (source == nullptr)
    {
        ESP_LOGW(TAG, "ERROR display not ready");
        return false;
    }
    if (snap == nullptr)
    {
        const size_t pixels = static_cast<size_t>(src_w) * src_h;
        packed_cap = pixels * 2 + pixels / 128 + 16;
        snap = static_cast<uint16_t*>(heap_caps_malloc(pixels * 2, MALLOC_CAP_SPIRAM));
        packed = static_cast<uint8_t*>(heap_caps_malloc(packed_cap, MALLOC_CAP_SPIRAM));
        if (snap == nullptr || packed == nullptr)
        {
            free(snap);
            free(packed);
            snap = nullptr;
            packed = nullptr;
            ESP_LOGW(TAG, "ERROR no PSRAM for the mirror buffers");
            return false;
        }
    }
    if (task == nullptr)
    {
        // Priority 0: it only uses idle time, so streaming never slows the face.
        if (xTaskCreate(mirror_task, "frost_mirror", 4096, nullptr, tskIDLE_PRIORITY, &task) != pdPASS)
        {
            task = nullptr;
            ESP_LOGW(TAG, "ERROR could not start the mirror task");
            return false;
        }
    }
    return true;
}
}  // namespace

void display_mirror_attach(const uint16_t* frame, int width, int height)
{
    source = frame;
    src_w = width;
    src_h = height;
}

void display_mirror_frame_presented()
{
    if (!streaming() || snap == nullptr)
    {
        return;
    }
    const uint32_t now = now_ms();
    last_present_ms.store(now);
    if (static_cast<int32_t>(now - last_capture_ms.load()) < static_cast<int32_t>(interval_ms.load()))
    {
        dirty.store(true);
        return;
    }
    bool expected = false;
    if (!busy.compare_exchange_strong(expected, true))
    {
        dirty.store(true);
        return;
    }
    dirty.store(false);
    last_capture_ms.store(now);
    capture();
    xTaskNotifyGive(task);
}

bool display_mirror_handle_line(const char* line)
{
    static const char PREFIX[] = "FROST MIRROR";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0)
    {
        return false;
    }
    const char* rest = line + sizeof(PREFIX) - 1;
    while (*rest == ' ')
    {
        ++rest;
    }
    if (std::strncmp(rest, "ON", 2) == 0)
    {
        int fps = 4;
        int sc = 2;
        std::sscanf(rest + 2, "%d %d", &fps, &sc);
        fps = fps < 1 ? 1 : (fps > 8 ? 8 : fps);
        sc = sc < 1 ? 1 : (sc > 3 ? 3 : sc);
        if (!ensure_ready())
        {
            return true;
        }
        const bool was_on = streaming();
        const bool changed = sc != scale.load() || static_cast<uint32_t>(1000 / fps) != interval_ms.load();
        if (changed)
        {
            // Wait for an in-flight frame before changing its size.
            while (busy.load())
            {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            scale.store(sc);
            interval_ms.store(static_cast<uint32_t>(1000 / fps));
        }
        lease_until.store(now_ms() + LEASE_MS);
        if (!was_on || changed)
        {
            snap_request.store(true);
            ESP_LOGI(TAG, "ON %dx%d up to %d fps", src_w / sc, src_h / sc, fps);
        }
        return true;
    }
    if (std::strncmp(rest, "OFF", 3) == 0)
    {
        lease_until.store(0);
        ESP_LOGI(TAG, "OFF");
        return true;
    }
    if (std::strncmp(rest, "SNAP", 4) == 0)
    {
        if (ensure_ready())
        {
            snap_request.store(true);
        }
        return true;
    }
    if (std::strncmp(rest, "CRC", 3) == 0)
    {
        // CRC-32 of the full-resolution frame buffer: compares two builds screen by screen
        // without streaming the picture ("FMIR CRC <hex> <w>x<h>").
        if (source && src_w > 0 && src_h > 0)
        {
            const uint32_t crc = aura_live_crc32(reinterpret_cast<const uint8_t*>(source),
                                                 static_cast<size_t>(src_w) * static_cast<size_t>(src_h) * 2U, 0);
            std::printf("FMIR CRC %08lx %dx%d\n", static_cast<unsigned long>(crc), src_w, src_h);
            fflush(stdout);
        }
        return true;
    }
    ESP_LOGW(TAG, "ERROR unknown command: %s", line);
    return true;
}
