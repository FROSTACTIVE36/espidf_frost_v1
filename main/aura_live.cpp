#include "aura_live.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "cJSON.h"

namespace
{

std::mutex live_mutex;
std::vector<AuraLiveExpr> live;

const char* const PARAM_NAMES[AL_PARAM_COUNT] = {
    "open", "tilt", "low", "pupil", "gx", "gy", "rot", "dx", "dy", "sparkle", "drip", "sx", "sy", "blink"};

int param_index(const char* name)
{
    for (int i = 0; i < AL_PARAM_COUNT; ++i)
    {
        if (strcmp(name, PARAM_NAMES[i]) == 0) return i;
    }
    return -1;
}

int ease_index(const char* name)
{
    static const char* const names[] = {"lin", "in", "out", "io", "back"};
    for (int i = 0; i < 5; ++i)
    {
        if (strcmp(name, names[i]) == 0) return i;
    }
    return -1;
}

int shape_index(const char* name)
{
    static const char* const names[] = {"eye", "closed", "arc", "wink"};
    for (int i = 0; i < 4; ++i)
    {
        if (strcmp(name, names[i]) == 0) return i;
    }
    return -1;
}

bool parse_color(const char* s, uint32_t* out)
{
    if (!s || s[0] != '#' || strlen(s) != 7) return false;
    char* end = nullptr;
    const unsigned long v = strtoul(s + 1, &end, 16);
    if (!end || *end) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

void copy_text(char* dst, size_t n, const char* src)
{
    snprintf(dst, n, "%s", src ? src : "");
}

bool fail(char* err, size_t err_len, const char* fmt, const char* a = "", const char* b = "")
{
    if (err && err_len) snprintf(err, err_len, fmt, a, b);
    return false;
}

float number_or(const cJSON* obj, const char* key, float fallback)
{
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) && std::isfinite(v->valuedouble) ? static_cast<float>(v->valuedouble) : fallback;
}

bool parse_pose(const cJSON* p, AuraLivePose& pose, const char* id, char* err, size_t err_len)
{
    if (!p) return true;  // defaults
    if (!cJSON_IsObject(p)) return fail(err, err_len, "%s: pose must be an object", id);
    pose.open = number_or(p, "open", pose.open);
    pose.w = number_or(p, "w", pose.w);
    pose.h = number_or(p, "h", pose.h);
    pose.tilt = number_or(p, "tilt", pose.tilt);
    pose.low = number_or(p, "low", pose.low);
    pose.pupil = number_or(p, "pupil", pose.pupil);
    pose.gx = number_or(p, "gx", pose.gx);
    pose.gy = number_or(p, "gy", pose.gy);
    pose.rot = number_or(p, "rot", pose.rot);
    pose.drip = number_or(p, "drip", pose.drip);
    pose.sparkle = number_or(p, "sparkle", pose.sparkle);
    pose.zz = number_or(p, "zz", pose.zz);
    pose.dim = number_or(p, "dim", pose.dim);
    if (pose.w < 8 || pose.w > 110 || pose.h < 8 || pose.h > 110)
        return fail(err, err_len, "%s: eye size w/h must be 8-110 px", id);
    const cJSON* col = cJSON_GetObjectItemCaseSensitive(p, "col");
    if (col && !parse_color(cJSON_GetStringValue(col), &pose.col))
        return fail(err, err_len, "%s: col must look like #RRGGBB", id);
    const cJSON* shape = cJSON_GetObjectItemCaseSensitive(p, "shape");
    if (shape)
    {
        const int s = cJSON_IsString(shape) ? shape_index(shape->valuestring) : -1;
        if (s < 0) return fail(err, err_len, "%s: shape must be eye, closed, arc or wink", id);
        pose.shape = static_cast<uint8_t>(s);
    }
    return true;
}

bool parse_tracks(const cJSON* tracks, AuraLiveExpr& e, char* err, size_t err_len)
{
    if (!tracks) return true;
    if (!cJSON_IsObject(tracks)) return fail(err, err_len, "%s: tracks must be an object", e.id);
    const cJSON* tr = nullptr;
    cJSON_ArrayForEach(tr, tracks)
    {
        const int p = param_index(tr->string);
        if (p < 0) return fail(err, err_len, "%s: unknown track %s", e.id, tr->string);
        if (!cJSON_IsArray(tr)) return fail(err, err_len, "%s: track %s must be a list", e.id, tr->string);
        const int n = cJSON_GetArraySize(tr);
        if (n < 1 || static_cast<size_t>(n) > AURA_LIVE_MAX_KEYS)
            return fail(err, err_len, "%s: track %s needs 1-64 keys", e.id, tr->string);
        AuraLiveTrack track;
        track.param = static_cast<uint8_t>(p);
        track.keys.reserve(n);
        const cJSON* k = nullptr;
        cJSON_ArrayForEach(k, tr)
        {
            const int kn = cJSON_IsArray(k) ? cJSON_GetArraySize(k) : 0;
            const cJSON* kt = cJSON_GetArrayItem(k, 0);
            const cJSON* kv = cJSON_GetArrayItem(k, 1);
            const cJSON* ke = cJSON_GetArrayItem(k, 2);
            if (kn < 2 || !cJSON_IsNumber(kt) || !cJSON_IsNumber(kv) || !std::isfinite(kv->valuedouble))
                return fail(err, err_len, "%s: track %s has a key that is not [t, value, ease]", e.id, tr->string);
            const double t = kt->valuedouble;
            if (t < 0 || t > 65535) return fail(err, err_len, "%s: track %s key time out of range", e.id, tr->string);
            int ease = AL_IO;
            if (ke && !cJSON_IsNull(ke))
            {
                ease = cJSON_IsString(ke) ? ease_index(ke->valuestring) : -1;
                if (ease < 0) return fail(err, err_len, "%s: track %s has an unknown ease", e.id, tr->string);
            }
            AuraLiveKey key{static_cast<uint16_t>(std::lround(t)), static_cast<float>(kv->valuedouble), static_cast<uint8_t>(ease)};
            if (!track.keys.empty() && key.t < track.keys.back().t)
                return fail(err, err_len, "%s: track %s key times go backwards", e.id, tr->string);
            track.keys.push_back(key);
        }
        e.tracks.push_back(std::move(track));
    }
    return true;
}

bool parse_expression(const cJSON* x, AuraLiveExpr& e, char* err, size_t err_len)
{
    const char* id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "id"));
    if (!id || !*id) return fail(err, err_len, "an expression has no id");
    if (strlen(id) >= sizeof(e.id)) return fail(err, err_len, "id %s is longer than 23 characters", id);
    for (const char* c = id; *c; ++c)
    {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-'))
            return fail(err, err_len, "id %s: use a-z, 0-9, _ or -", id);
    }
    copy_text(e.id, sizeof(e.id), id);
    const char* label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "label"));
    copy_text(e.label, sizeof(e.label), label && *label ? label : id);
    e.loop = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(x, "loop"));
    const char* kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "kind"));
    e.reaction = !(kind && strcmp(kind, "mood") == 0);
    const float dur = number_or(x, "dur", 0);
    if (dur < 100 || dur > 60000) return fail(err, err_len, "%s: dur must be 100-60000 ms", id);
    e.dur_ms = static_cast<uint16_t>(std::lround(dur));
    const float secs = number_or(x, "seconds", dur / 1000.0f);
    e.show_ms = static_cast<uint32_t>(std::lround(std::max(0.2f, std::min(120.0f, secs)) * 1000.0f));
    if (!parse_pose(cJSON_GetObjectItemCaseSensitive(x, "pose"), e.pose, e.id, err, err_len)) return false;
    return parse_tracks(cJSON_GetObjectItemCaseSensitive(x, "tracks"), e, err, err_len);
}

float ease(uint8_t e, float u)
{
    switch (e)
    {
        case AL_LIN: return u;
        case AL_IN: return u * u * u;
        case AL_OUT: return 1.0f - std::pow(1.0f - u, 3.0f);
        case AL_BACK:
        {
            const float c = 1.70158f, v = u - 1.0f;
            return 1.0f + (c + 1.0f) * v * v * v + c * v * v;
        }
        case AL_IO:
        default: return u < 0.5f ? 4.0f * u * u * u : 1.0f - 4.0f * std::pow(1.0f - u, 3.0f);
    }
}

float eval_keys(const std::vector<AuraLiveKey>& k, float t)
{
    if (t <= k[0].t) return k[0].v;
    const auto next = std::find_if(k.begin() + 1, k.end(), [t](const AuraLiveKey& key) { return t <= key.t; });
    if (next == k.end()) return k.back().v;
    const AuraLiveKey& prev = *(next - 1);
    const float u = (t - prev.t) / static_cast<float>(next->t - prev.t);
    return prev.v + (next->v - prev.v) * ease(next->e, u);
}

/* ---- transfer state (only touched from the console task) ---- */
std::vector<uint8_t> rx;
size_t rx_expected = 0;
long rx_next_seq = 0;
bool rx_open = false;

int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool b64_append(const char* s, std::vector<uint8_t>& out)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (const char* c = s; *c; ++c, ++n)
    {
        if (*c == '=') break;
        const int v = b64_value(*c);
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return n > 0;
}

void reply(AuraLiveLog log, const char* text)
{
    if (log) log(text);
}

void reply(AuraLiveLog log, const char* fmt, const char* arg)
{
    char msg[200];
    snprintf(msg, sizeof(msg), fmt, arg);
    if (log) log(msg);
}

void reset_rx()
{
    rx.clear();
    rx.shrink_to_fit();
    rx_expected = 0;
    rx_next_seq = 0;
    rx_open = false;
}

} // namespace

uint32_t aura_live_crc32(const uint8_t* data, size_t len, uint32_t crc)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

bool aura_live_load_json(const char* text, size_t len, char* err, size_t err_len)
{
    if (!text || len == 0) return fail(err, err_len, "empty bundle");
    if (len > AURA_LIVE_MAX_BYTES) return fail(err, err_len, "bundle is larger than 32 KB");
    cJSON* root = cJSON_ParseWithLength(text, len);
    if (!root) return fail(err, err_len, "not valid JSON");

    std::vector<AuraLiveExpr> next;
    bool ok = true;
    const char* schema = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "schema"));
    const cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "expressions");
    if (!schema || strcmp(schema, "frost.aura.anim") != 0)
        ok = fail(err, err_len, "not a frost.aura.anim bundle");
    else if (number_or(root, "version", 0) != 1)
        ok = fail(err, err_len, "unsupported bundle version");
    else if (!cJSON_IsArray(list))
        ok = fail(err, err_len, "expressions must be a list");
    else if (static_cast<size_t>(cJSON_GetArraySize(list)) > AURA_LIVE_MAX_EXPRESSIONS)
        ok = fail(err, err_len, "more than 32 expressions");
    else
    {
        const cJSON* x = nullptr;
        cJSON_ArrayForEach(x, list)
        {
            AuraLiveExpr e{};
            e.pose = AuraLivePose{};
            if (!parse_expression(x, e, err, err_len)) { ok = false; break; }
            const bool duplicate = std::any_of(next.begin(), next.end(),
                                               [&e](const AuraLiveExpr& o) { return strcmp(o.id, e.id) == 0; });
            if (duplicate) { ok = fail(err, err_len, "id %s is used twice", e.id); break; }
            next.push_back(std::move(e));
        }
    }
    cJSON_Delete(root);
    if (!ok) return false;

    std::lock_guard<std::mutex> lock(live_mutex);
    live.swap(next);
    return true;
}

void aura_live_clear()
{
    std::vector<AuraLiveExpr> empty;
    std::lock_guard<std::mutex> lock(live_mutex);
    live.swap(empty);
}

size_t aura_live_count()
{
    std::lock_guard<std::mutex> lock(live_mutex);
    return live.size();
}

int aura_live_find(const char* id)
{
    std::lock_guard<std::mutex> lock(live_mutex);
    const auto it = std::find_if(live.begin(), live.end(), [id](const AuraLiveExpr& e) { return strcmp(e.id, id) == 0; });
    return it == live.end() ? -1 : static_cast<int>(it - live.begin());
}

void aura_live_with(int index, void (*fn)(const AuraLiveExpr* e, void* ctx), void* ctx)
{
    std::lock_guard<std::mutex> lock(live_mutex);
    fn(index >= 0 && static_cast<size_t>(index) < live.size() ? &live[index] : nullptr, ctx);
}

bool aura_live_info(int index, char* label, size_t label_len, uint32_t* show_ms, bool* loop)
{
    std::lock_guard<std::mutex> lock(live_mutex);
    if (index < 0 || static_cast<size_t>(index) >= live.size()) return false;
    const AuraLiveExpr& e = live[index];
    if (label) copy_text(label, label_len, e.label);
    if (show_ms) *show_ms = e.show_ms;
    if (loop) *loop = e.loop;
    return true;
}

void aura_live_eval(const AuraLiveExpr& e, uint32_t t_ms, float out[AL_PARAM_COUNT])
{
    for (int i = 0; i < AL_PARAM_COUNT; ++i) out[i] = 0.0f;
    out[AL_SX] = out[AL_SY] = out[AL_BLINK] = 1.0f;
    float t;
    if (e.loop)
    {
        // "seconds" stretches one loop cycle, as in the portal's simulator.
        const double scaled = static_cast<double>(t_ms) * e.dur_ms / std::max<uint32_t>(1, e.show_ms);
        t = static_cast<float>(std::fmod(scaled, static_cast<double>(e.dur_ms)));
    }
    else
    {
        t = static_cast<float>(std::min<uint32_t>(t_ms, e.dur_ms));
    }
    for (const auto& tr : e.tracks) out[tr.param] = eval_keys(tr.keys, t);
}

AuraLiveCmd aura_live_handle_line(const char* line, int* play_index, AuraLiveLog log)
{
    static const char PREFIX[] = "FROST ANIM ";
    if (strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return AuraLiveCmd::NOT_MINE;
    const char* cmd = line + sizeof(PREFIX) - 1;

    if (strncmp(cmd, "BEGIN ", 6) == 0)
    {
        char* end = nullptr;
        const unsigned long n = strtoul(cmd + 6, &end, 10);
        reset_rx();
        if (!end || *end || n == 0 || n > AURA_LIVE_MAX_BYTES)
        {
            reply(log, "ERROR size must be 1-32768 bytes");
            return AuraLiveCmd::HANDLED;
        }
        rx.reserve(n + 4);
        rx_expected = n;
        rx_open = true;
        char num[16];
        snprintf(num, sizeof(num), "%lu", n);
        reply(log, "READY %s", num);
        return AuraLiveCmd::HANDLED;
    }
    if (strncmp(cmd, "DATA ", 5) == 0)
    {
        char* end = nullptr;
        const long seq = strtol(cmd + 5, &end, 10);
        if (!rx_open)
        {
            reply(log, "ERROR no transfer open (send BEGIN first)");
            return AuraLiveCmd::HANDLED;
        }
        if (!end || *end != ' ' || seq != rx_next_seq)
        {
            reply(log, "ERROR chunk out of order");
            reset_rx();
            return AuraLiveCmd::HANDLED;
        }
        if (!b64_append(end + 1, rx) || rx.size() > rx_expected)
        {
            reply(log, "ERROR bad chunk");
            reset_rx();
            return AuraLiveCmd::HANDLED;
        }
        ++rx_next_seq;
        char num[16];
        snprintf(num, sizeof(num), "%ld", seq);
        reply(log, "ACK %s", num);
        return AuraLiveCmd::HANDLED;
    }
    if (strncmp(cmd, "END ", 4) == 0)
    {
        if (!rx_open)
        {
            reply(log, "ERROR no transfer open (send BEGIN first)");
            return AuraLiveCmd::HANDLED;
        }
        const uint32_t want = static_cast<uint32_t>(strtoul(cmd + 4, nullptr, 16));
        if (rx.size() != rx_expected)
        {
            reply(log, "ERROR got fewer bytes than BEGIN said");
            reset_rx();
            return AuraLiveCmd::HANDLED;
        }
        if (aura_live_crc32(rx.data(), rx.size()) != want)
        {
            reply(log, "ERROR checksum mismatch");
            reset_rx();
            return AuraLiveCmd::HANDLED;
        }
        char err[120] = "";
        const bool ok = aura_live_load_json(reinterpret_cast<const char*>(rx.data()), rx.size(), err, sizeof(err));
        reset_rx();
        if (!ok)
        {
            reply(log, "ERROR %s", err);
            return AuraLiveCmd::HANDLED;
        }
        char num[16];
        snprintf(num, sizeof(num), "%u", static_cast<unsigned>(aura_live_count()));
        reply(log, "LOADED %s", num);
        return AuraLiveCmd::HANDLED;
    }
    if (strncmp(cmd, "PLAY ", 5) == 0)
    {
        const int i = aura_live_find(cmd + 5);
        if (i < 0)
        {
            reply(log, "ERROR no live expression %s", cmd + 5);
            return AuraLiveCmd::HANDLED;
        }
        if (play_index) *play_index = i;
        reply(log, "PLAY %s", cmd + 5);
        return AuraLiveCmd::PLAY;
    }
    if (strcmp(cmd, "STOP") == 0)
    {
        reply(log, "STOP");
        return AuraLiveCmd::STOP;
    }
    if (strcmp(cmd, "LIST") == 0)
    {
        char msg[190] = "LIST ";
        {
            std::lock_guard<std::mutex> lock(live_mutex);
            for (size_t i = 0; i < live.size(); ++i)
            {
                const size_t used = strlen(msg);
                if (used + strlen(live[i].id) + 2 >= sizeof(msg)) break;
                if (i) strcat(msg, ",");
                strcat(msg, live[i].id);
            }
        }
        if (log) log(msg);
        return AuraLiveCmd::HANDLED;
    }
    reply(log, "ERROR unknown command");
    return AuraLiveCmd::HANDLED;
}
