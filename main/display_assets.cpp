#define DISPLAY_ASSETS_DATA
#include "display_assets.hpp"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "miniz.h"   // ROM tinfl (esp_rom)

#include "aura_live.hpp"   // aura_live_crc32 (zlib-compatible CRC-32)

namespace
{
const char* TAG = "FROST_ASSET";
constexpr int COUNT = static_cast<int>(DisplayAsset::COUNT);
uint16_t* pixels[COUNT] = {};
bool failed[COUNT] = {};
}

const uint16_t* display_asset(DisplayAsset asset)
{
    const int i = static_cast<int>(asset);
    if (i < 0 || i >= COUNT) return nullptr;
    if (pixels[i] || failed[i]) return pixels[i];

    const DisplayAssetInfo& a = DISPLAY_ASSETS[i];
    const int64_t t0 = esp_timer_get_time();
    auto* buf = static_cast<uint16_t*>(heap_caps_malloc(a.raw_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf)
    {
        ESP_LOGE(TAG, "%s: no PSRAM for %u bytes", a.name, static_cast<unsigned>(a.raw_len));
        failed[i] = true;
        return nullptr;
    }
    // The decompressor state is about 11 KB: on the heap, not on the calling task's stack
    // (tinfl_decompress_mem_to_mem keeps it on the stack and overflows the main task).
    auto* d = static_cast<tinfl_decompressor*>(heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t n = 0;
    if (d)
    {
        tinfl_init(d);
        size_t in_len = a.z_len;
        size_t out_len = a.raw_len;
        auto* out = reinterpret_cast<mz_uint8*>(buf);
        const tinfl_status st = tinfl_decompress(d, a.z, &in_len, out, out, &out_len,
                                                 TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        n = st == TINFL_STATUS_DONE ? out_len : 0;
        heap_caps_free(d);
    }
    const uint32_t crc = n == a.raw_len ? aura_live_crc32(reinterpret_cast<const uint8_t*>(buf), n, 0) : 0;
    if (n != a.raw_len || crc != a.crc)
    {
        ESP_LOGE(TAG, "%s: inflate failed (%d of %u bytes, crc %08lx, want %08lx)", a.name, static_cast<int>(n),
                 static_cast<unsigned>(a.raw_len), static_cast<unsigned long>(crc), static_cast<unsigned long>(a.crc));
        heap_caps_free(buf);
        failed[i] = true;
        return nullptr;
    }
    pixels[i] = buf;
    ESP_LOGI(TAG, "%s: %u -> %u bytes in PSRAM, crc %08lx ok, %lld us", a.name, static_cast<unsigned>(a.z_len),
             static_cast<unsigned>(a.raw_len), static_cast<unsigned long>(crc),
             static_cast<long long>(esp_timer_get_time() - t0));
    return buf;
}

void display_asset_release(DisplayAsset asset)
{
    const int i = static_cast<int>(asset);
    if (i < 0 || i >= COUNT || !pixels[i]) return;
    heap_caps_free(pixels[i]);
    pixels[i] = nullptr;
}
