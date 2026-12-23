#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

/*
 * Live eye expressions sent from the FROST console (designed in the
 * Animation building portal), held in RAM next to the built-in ones.
 *
 * Bundle format (JSON, schema "frost.aura.anim", version 1):
 *   {"schema":"frost.aura.anim","version":1,"expressions":[
 *     {"id":"sparkly","label":"Sparkly","loop":true,"dur":2400,"seconds":2.4,
 *      "pose":{"col":"#8FF5D6","shape":"eye","open":1,"w":62,"h":74,...},
 *      "tracks":{"dy":[[0,0],[300,-6,"out"],...],"blink":[...]}}]}
 * Track values are offsets on the pose (sx, sy and blink are multipliers),
 * key = [t_ms, value, ease], ease one of lin, in, out, io (default), back.
 *
 * Serial protocol (one line each, handled by aura_live_handle_line):
 *   FROST ANIM BEGIN <bytes>        start a transfer
 *   FROST ANIM DATA <seq> <base64>  next chunk; replies "ACK <seq>"
 *   FROST ANIM END <crc32-hex>      check and load; replies "LOADED <n> ..."
 *   FROST ANIM PLAY <id>            play one live expression (loops)
 *   FROST ANIM STOP                 stop playing
 *   FROST ANIM LIST                 replies "LIST id,id,..."
 * Errors reply "ERROR <reason>". Replies go to the log as "FROST_ANIM: ...".
 */

/* Parameter order matches aura_face.cpp's Param enum. */
enum AuraLiveParam : uint8_t
{
    AL_OPEN, AL_TILT, AL_LOW, AL_PUPIL, AL_GX, AL_GY, AL_ROT, AL_DX, AL_DY,
    AL_SPARKLE, AL_DRIP, AL_SX, AL_SY, AL_BLINK, AL_PARAM_COUNT
};

/* Ease order matches aura_face.cpp's Ease enum. */
enum AuraLiveEase : uint8_t
{
    AL_LIN, AL_IN, AL_OUT, AL_IO, AL_BACK
};

/* Shape order matches aura_face.cpp's Shape enum. */
enum AuraLiveShape : uint8_t
{
    AL_EYE, AL_CLOSED, AL_ARC, AL_WINK
};

struct AuraLiveKey
{
    uint16_t t;
    float v;
    uint8_t e;
};

struct AuraLiveTrack
{
    uint8_t param;
    std::vector<AuraLiveKey> keys;
};

struct AuraLivePose
{
    float open = .86f, w = 58, h = 70, tilt = 0, low = 0, pupil = 1, gx = 0, gy = 0, rot = 0;
    float drip = 0, sparkle = 0, zz = 0, dim = 1;
    uint32_t col = 0x5DCAA5;
    uint8_t shape = AL_EYE;
};

struct AuraLiveExpr
{
    char id[24];
    char label[24];
    bool loop;
    bool reaction;
    uint16_t dur_ms;     // one keyframe cycle
    uint32_t show_ms;    // how long one cycle (loop) or the whole reaction is shown
    AuraLivePose pose;
    std::vector<AuraLiveTrack> tracks;
};

constexpr size_t AURA_LIVE_MAX_BYTES = 32768;
constexpr size_t AURA_LIVE_MAX_EXPRESSIONS = 32;
constexpr size_t AURA_LIVE_MAX_KEYS = 64;

/* Replace the live set from a bundle. On error the old set stays. */
bool aura_live_load_json(const char* text, size_t len, char* err, size_t err_len);
void aura_live_clear();
size_t aura_live_count();
int aura_live_find(const char* id);

/*
 * Run fn with the live expression at index (nullptr if out of range) while
 * the set is locked, so a new upload cannot free it mid-frame.
 */
void aura_live_with(int index, void (*fn)(const AuraLiveExpr* e, void* ctx), void* ctx);

/* Copy a few facts about one expression (false if out of range). */
bool aura_live_info(int index, char* label, size_t label_len, uint32_t* show_ms, bool* loop);

/* Offsets / multipliers of every parameter at t_ms (same rules as built-ins). */
void aura_live_eval(const AuraLiveExpr& e, uint32_t t_ms, float out[AL_PARAM_COUNT]);

enum class AuraLiveCmd : uint8_t
{
    NOT_MINE = 0,  // not a FROST ANIM line
    HANDLED,
    PLAY,          // *play_index is set
    STOP,
    INVALID        // the uploaded bundle was refused; the faces stay as they were (E29)
};

using AuraLiveLog = void (*)(const char* msg);

/* Handle one serial console line. Replies are passed to log (no newline). */
AuraLiveCmd aura_live_handle_line(const char* line, int* play_index, AuraLiveLog log);

/* Exposed for tests. */
uint32_t aura_live_crc32(const uint8_t* data, size_t len, uint32_t crc = 0);
