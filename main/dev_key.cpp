#include "dev_key.hpp"

#include <cctype>
#include <cstdint>
#include <cstring>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "psa/crypto.h"

namespace
{
constexpr char TAG[] = "FROST_DEVKEY";
constexpr char NVS_NS[] = "frost_fact";
constexpr char NVS_KEY[] = "devkey_h";
constexpr char SALT[] = "FROST-DEV-v1";
constexpr std::size_t HASH_LEN = 32;

bool valid_key(const char* key)
{
    const std::size_t length = key ? std::strlen(key) : 0;
    if (length < 16 || length > 64) return false;
    for (std::size_t i = 0; i < length; ++i)
    {
        if (!std::isalnum(static_cast<unsigned char>(key[i]))) return false;
    }
    return true;
}

bool hash_key(const char* key, uint8_t (&out)[HASH_LEN])
{
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_BASE);

    uint8_t input[sizeof(SALT) + sizeof(mac) + 64] = {};
    std::size_t n = 0;
    std::memcpy(input + n, SALT, sizeof(SALT) - 1);
    n += sizeof(SALT) - 1;
    std::memcpy(input + n, mac, sizeof(mac));
    n += sizeof(mac);
    const std::size_t key_length = std::strlen(key);
    if (key_length > 64) return false;
    std::memcpy(input + n, key, key_length);
    n += key_length;

    psa_crypto_init();
    std::size_t written = 0;
    const psa_status_t status = psa_hash_compute(PSA_ALG_SHA_256, input, n, out, HASH_LEN, &written);
    std::memset(input, 0, sizeof(input));
    return status == PSA_SUCCESS && written == HASH_LEN;
}

bool load_hash(uint8_t (&out)[HASH_LEN])
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &handle) != ESP_OK) return false;
    std::size_t size = HASH_LEN;
    const esp_err_t result = nvs_get_blob(handle, NVS_KEY, out, &size);
    nvs_close(handle);
    return result == ESP_OK && size == HASH_LEN;
}

bool store_hash(const uint8_t* hash)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t result = hash ? nvs_set_blob(handle, NVS_KEY, hash, HASH_LEN) : nvs_erase_key(handle, NVS_KEY);
    if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result == ESP_OK;
}
}

bool dev_key_is_provisioned()
{
    uint8_t stored[HASH_LEN];
    return load_hash(stored);
}

bool dev_key_matches(const char* key)
{
    uint8_t stored[HASH_LEN];
    uint8_t given[HASH_LEN];
    if (!valid_key(key) || !load_hash(stored) || !hash_key(key, given)) return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < HASH_LEN; ++i) difference |= static_cast<unsigned>(stored[i] ^ given[i]);
    return difference == 0;
}

bool dev_key_handle_line(const char* line)
{
    static constexpr char PREFIX[] = "FROST FACTORY DEVKEY";
    if (line == nullptr || std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return false;
    const char* arg = line + sizeof(PREFIX) - 1;
    while (*arg == ' ') ++arg;

    if (std::strncmp(arg, "SET ", 4) == 0)
    {
        const char* key = arg + 4;
        uint8_t hash[HASH_LEN];
        if (!valid_key(key))
        {
            ESP_LOGW(TAG, "ERR key must be 16..64 letters or digits");
        }
        else if (!hash_key(key, hash) || !store_hash(hash))
        {
            ESP_LOGE(TAG, "ERR could not save the key");
        }
        else
        {
            ESP_LOGI(TAG, "OK key set (only its hash is stored)");
        }
        return true;
    }
    if (std::strcmp(arg, "CLEAR") == 0)
    {
        ESP_LOGI(TAG, "%s", store_hash(nullptr) ? "OK key cleared" : "ERR could not clear the key");
        return true;
    }
    ESP_LOGI(TAG, "%s", dev_key_is_provisioned() ? "set" : "none");
    return true;
}
