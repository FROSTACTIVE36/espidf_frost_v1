// Host test for main/aura_live.cpp: bundle parsing, the FROST ANIM serial
// protocol, and that a portal export plays the same as the built-in tables.
//   tools/anim_test/run.sh <bundle.json>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "aura_live.hpp"
#include "aura_types.hpp"

namespace builtin {
#include "builtin_tables.inc"
}

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::vector<std::string> replies;
static void cap(const char* m) { replies.push_back(m); }

static std::string b64(const std::string& in)
{
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; int val = 0, bits = -6;
    for (unsigned char c : in) { val = (val << 8) + c; bits += 8; while (bits >= 0) { out.push_back(T[(val >> bits) & 0x3F]); bits -= 6; } }
    if (bits > -6) out.push_back(T[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

static std::string send(const std::string& json, size_t chunk = 120)
{
    replies.clear();
    char line[300];
    snprintf(line, sizeof(line), "FROST ANIM BEGIN %zu", json.size());
    aura_live_handle_line(line, nullptr, cap);
    for (size_t off = 0, seq = 0; off < json.size(); off += chunk, ++seq)
    {
        std::string l = "FROST ANIM DATA " + std::to_string(seq) + " " + b64(json.substr(off, chunk));
        CHECK(l.size() < 256);
        aura_live_handle_line(l.c_str(), nullptr, cap);
    }
    snprintf(line, sizeof(line), "FROST ANIM END %08x",
             aura_live_crc32(reinterpret_cast<const uint8_t*>(json.data()), json.size()));
    aura_live_handle_line(line, nullptr, cap);
    return replies.empty() ? "" : replies.back();
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: %s bundle.json\n", argv[0]); return 2; }
    std::ifstream f(argv[1]); std::stringstream ss; ss << f.rdbuf();
    std::string bundle = ss.str();

    // crc32 check value
    CHECK(aura_live_crc32(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xCBF43926u);

    // full transfer over the serial protocol
    std::string last = send(bundle);
    printf("transfer of %zu bytes -> %s\n", bundle.size(), last.c_str());
    CHECK(last.rfind("LOADED ", 0) == 0);
    CHECK(replies.front().rfind("READY ", 0) == 0);
    CHECK(replies[1] == "ACK 0");
    const size_t n = aura_live_count();
    CHECK(n == static_cast<size_t>(AuraExpr::COUNT));

    // every built-in expression from the portal plays like the firmware's own table
    static const char* ids[] = {"settled","refrosted","sleepy","slushy","asleep","alert","ask","nudge","joy",
                                "wink","droop","gulp","lookup","focus","peek","curious","wake"};
    double worst = 0; const char* worst_id = "";
    for (int x = 0; x < static_cast<int>(AuraExpr::COUNT); ++x)
    {
        const int i = aura_live_find(ids[x]);
        CHECK(i >= 0);
        if (i < 0) continue;
        struct Ctx { int x; double* worst; const char** wid; const char* id; } c{x, &worst, &worst_id, ids[x]};
        aura_live_with(i, [](const AuraLiveExpr* e, void* p) {
            Ctx& c = *static_cast<Ctx*>(p);
            CHECK(e->dur_ms == builtin::ANIMS[c.x].dur);
            CHECK(e->loop == builtin::ANIMS[c.x].loop);
            for (uint32_t t = 0; t < 20000; t += 37)
            {
                float a[AL_PARAM_COUNT], b[builtin::P_COUNT];
                aura_live_eval(*e, t, a);
                builtin::anim_at(static_cast<AuraExpr>(c.x), t, b);
                for (int k = 0; k < AL_PARAM_COUNT; ++k)
                {
                    const double d = std::fabs(a[k] - b[k]);
                    if (d > *c.worst) { *c.worst = d; *c.wid = c.id; }
                }
            }
        }, &c);
    }
    printf("largest difference to the built-in tables: %.5f (%s)\n", worst, worst_id);
    CHECK(worst < 1e-3);

    // play / list / stop
    int idx = -1;
    CHECK(aura_live_handle_line("FROST ANIM PLAY joy", &idx, cap) == AuraLiveCmd::PLAY && idx == aura_live_find("joy"));
    CHECK(aura_live_handle_line("FROST ANIM PLAY nope", &idx, cap) == AuraLiveCmd::HANDLED && replies.back().rfind("ERROR", 0) == 0);
    CHECK(aura_live_handle_line("FROST ANIM STOP", &idx, cap) == AuraLiveCmd::STOP);
    aura_live_handle_line("FROST ANIM LIST", &idx, cap);
    CHECK(replies.back().rfind("LIST settled,refrosted", 0) == 0);
    CHECK(aura_live_handle_line("FROST DEMO GALLERY", &idx, cap) == AuraLiveCmd::NOT_MINE);

    // errors keep the old set
    CHECK(send("{\"schema\":\"frost.aura.anim\",\"version\":1,\"expressions\":[{\"id\":\"x\",\"dur\":50}]}").rfind("ERROR x: dur", 0) == 0);
    CHECK(send("{not json").rfind("ERROR not valid JSON", 0) == 0);
    CHECK(send("{\"schema\":\"frost.aura.anim\",\"version\":1,\"expressions\":[{\"id\":\"a\",\"dur\":500,\"tracks\":{\"dy\":[[100,0],[50,1]]}}]}")
              .find("backwards") != std::string::npos);
    CHECK(aura_live_count() == n);
    replies.clear();
    aura_live_handle_line("FROST ANIM DATA 0 AAAA", nullptr, cap);
    CHECK(replies.back().rfind("ERROR no transfer", 0) == 0);
    aura_live_handle_line("FROST ANIM BEGIN 10", nullptr, cap);
    aura_live_handle_line("FROST ANIM DATA 1 AAAA", nullptr, cap);
    CHECK(replies.back() == "ERROR chunk out of order");
    aura_live_handle_line("FROST ANIM BEGIN 4", nullptr, cap);
    aura_live_handle_line("FROST ANIM DATA 0 e30=", nullptr, cap);   // "{}"
    aura_live_handle_line("FROST ANIM END 0", nullptr, cap);
    CHECK(replies.back() == "ERROR got fewer bytes than BEGIN said");

    // a custom expression, with defaults for ease, pose fields and seconds stretching a loop
    CHECK(send("{\"schema\":\"frost.aura.anim\",\"version\":1,\"expressions\":[{\"id\":\"spin\",\"label\":\"Spin\",\"loop\":true,"
               "\"dur\":1000,\"seconds\":2,\"pose\":{\"col\":\"#FF0000\",\"shape\":\"arc\"},\"tracks\":{\"rot\":[[0,0],[1000,90,\"lin\"]]}}]}") == "LOADED 1");
    aura_live_with(0, [](const AuraLiveExpr* e, void*) {
        CHECK(e && e->pose.col == 0xFF0000 && e->pose.shape == AL_ARC && e->pose.w == 58);
        float o[AL_PARAM_COUNT];
        aura_live_eval(*e, 1000, o);   // 2 s per cycle -> half way
        CHECK(std::fabs(o[AL_ROT] - 45) < 0.01 && o[AL_SX] == 1);
    }, nullptr);

    printf(failures ? "%d FAILED\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
