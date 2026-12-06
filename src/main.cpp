// Project2DFX (SALodLights) for GTA San Andreas Android 2.11 (arm64), a native plugin loaded by Mod Loader for Android.
// Ported from ThirteenAG's III.VC.SA.IV.Project2DFX (GPLv3), source/SALodLights and source/LODLights.ixx:
//  - Distant lights: every lamp, neon and traffic light listed in SALodLights.dat gets a corona that stays visible up to
//    the far clip, takes over from the game's own corona where that fades out, and follows the game's clock, traffic
//    light phases and blink modes.
//  - View distance: metres added to the weather's far clip and fog start outdoors.
//  - Draw distance: the timecycle's LOD distance multiplier, outdoors.
//  - Detail distance: the IDE draw distance of non-LOD objects (300 m or less), interiors excepted.
//
// Every game address comes from an exported symbol. The struct offsets are those of this build of libGame.so, checked
// by its build id; any other build is left alone.
#include <android/log.h>
#include <link.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>
#include <shadowhook.h>
#include <xdl.h>
#include "distant/Vector.hpp"
#include "distant/DistantTraffic.hpp"
#include "distant/DistantCarMesh.hpp"
#include "distant/DistantBoatMesh.hpp"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "Project2DFX", __VA_ARGS__)
// What start-up did, logged again when the game starts (logd may drop lines written while the game loads)
static std::string startupLog;
#define NOTE(...) do { char note_[256]; snprintf(note_, sizeof note_, __VA_ARGS__); LOG("%s", note_); startupLog += note_; startupLog += "; "; } while (0)

namespace
{
    const char* kGame = "libGame.so";
    // GTA San Andreas 2.11 (com.rockstargames.gtasa), arm64-v8a
    const uint8_t kBuildId[20] = { 0x84, 0xa3, 0xaf, 0x6e, 0x60, 0x20, 0x3e, 0xfe, 0x45, 0xdc,
                                   0x9f, 0x06, 0xb7, 0x7c, 0xe5, 0xca, 0x9e, 0x9d, 0xac, 0xc9 };

    // CPlaceable: placement (x, y, z, heading) at +8, matrix pointer at +0x18 (position at +0x30 of it)
    // CEntity: model index at +0x32. CBaseModelInfo: draw distance at +0x38 (CFileLoader::LoadObject writes it)
    // CColourSet (CTimeCycle::m_CurrentColours, see CColourSet::CColourSet): sprite size +0x40, sprite brightness
    // +0x44, far clip +0x50, fog start +0x54, LOD distance multiplier +0xa8 (CRenderer::ConstructRenderList reads it)
    struct V3 { float x, y, z; };
    const V3& Pos(const void* p)
    {
        auto m = *(const uint8_t* const*)((const uint8_t*)p + 0x18);
        return *(const V3*)(m ? m + 0x30 : (const uint8_t*)p + 8);
    }
    int16_t ModelIndex(const void* e) { return *(const int16_t*)((const uint8_t*)e + 0x32); }
    float& DrawDistance(void* mi) { return *(float*)((uint8_t*)mi + 0x38); }

    void* g_game;
    template<class T> T sym(const char* name) { return (T)xdl_sym(g_game, name, nullptr); }

    // Game data
    void** modelInfoPtrs; size_t modelInfoCount;
    uint8_t* colours;
    uint8_t* clockHours; uint8_t* clockMinutes;
    uint32_t* timeMs; float* timeStep; float* fov; float* foggyness; float* underWaterness;
    int* currArea; int* exitEnterState;
    uint8_t* camera;                 // TheCamera
    uint8_t* scene;                  // Scene (RwCamera* at +8)
    void** coronaTexture;            // gpCoronaTexture[]
    void* (*GetModelInfo)(const char*, int*);
    int (*FindTrafficLightType)(void*);
    uint8_t (*LightForCars1)(); uint8_t (*LightForCars2)();
    bool (*CalcScreenCoors)(const V3&, V3*, float*, float*, bool, bool);
    // The buffered sprite: coronas go out in batches (FlushSpriteBuffer), not one draw call each, as on PC
    void (*RenderSprite)(float, float, float, float, float, uint8_t, uint8_t, uint8_t, int16_t, float, float, uint8_t);
    void (*FlushSpriteBuffer)();
    void (*RwRenderStateSet)(int, void*);
    void (*RwRenderStateGet)(int, void*);
    void (*AddPointLight)(uint8_t, V3, V3, float, float, float, float, uint8_t, bool, void*);
    bool (*StoreStaticShadow)(uint64_t, uint8_t, void*, V3*, float, float, float, float, int16_t, uint8_t, uint8_t, uint8_t,
                              float, float, float, bool, float);
    void* (*Get2dEffect)(void*, int);
    int (*Im3DTransform)(void*, uint32_t, void*, uint32_t);
    void (*Im3DRenderIndexed)(int, uint16_t*, int);
    void (*Im3DEnd)();
    void** shadowExplosionTex;       // gpShadowExplosionTex: shad_exp, the texture of every light pool in the dat

    float& Colour(int offset) { return *(float*)(colours + offset); }
    bool ExteriorView() { return *currArea == 0 && *exitEnterState == 0 && *underWaterness == 0.0f; }

    // ---- settings (<plugin folder>/SALodLights.ini, written with the defaults when missing) ----
    bool lights = true, pools = true, searchlights = true;
    int distantTraffic = 2, distantCars = 300;       // traffic: 0 off, 1 coronas, 2 3D cars and boats
    float lightSize = 1.0f, viewDistance = 500.0f, drawDistance = 1.5f, detailDistance = 1.5f, shadowDistance = 2.0f;

    const char* kDefaultIni =
        "; Project2DFX for GTA San Andreas Android 2.11\n"
        "; Distant lights read SALodLights.dat next to this file. Settings apply at once, except where it says\n"
        "; \"Read when the game starts\".\n"
        "[LIGHTS]\n"
        "; Distant coronas of lamps, neons and traffic lights (0 = off; turning them on is read when the game starts)\n"
        "DistantLights = 1\n"
        "; Size of the distant coronas (0.25 to 4)\n"
        "DistantLightSize = 1.0\n"
        "; Light pools under the lamps, drawn as the game's static shadows (0 = off)\n"
        "DistantLightShadows = 1\n"
        "; Light cones under the lamps marked for them in the dat (0 = off)\n"
        "Searchlights = 1\n"
        "; Distant traffic on the roads and the water past the game's own: 0 = off, 1 = a light per car,\n"
        "; 2 = 3D cars and boats with their lamps. Read when the game starts.\n"
        "DistantTraffic = 2\n"
        "; How many distant cars and boats are simulated (0 to 2000; the PC default is 1000). Read when the game starts.\n"
        "DistantCars = 300\n"
        "[DISTANCE]\n"
        "; Metres added to the weather's far clip and fog outdoors (0 to 3000; the PC default is 1000)\n"
        "ViewDistance = 500\n"
        "; LOD models' draw distance multiplier outdoors (1 to 5; the PC default is 2.5)\n"
        "DrawDistance = 1.5\n"
        "; Multiplier of objects with an IDE draw distance of 300 m or less, interiors excepted (1 to 4; the PC\n"
        "; default is 2). Read when the game starts.\n"
        "DetailDistance = 1.5\n"
        "; Multiplier of the static shadows' range: light pools, traffic lights, poles, fire, pickups (1 to 8; the PC\n"
        "; default is 4)\n"
        "ShadowDistance = 2\n";

    // Mod Loader sets ML_PLUGIN_DIR only while it loads this plugin, and the path only works then (it is relative)
    std::string pluginDir;
    std::string PluginFile(const char* name) { return pluginDir.empty() ? std::string() : pluginDir + "/" + name; }

    void LoadConfig(const std::string& path)
    {
        if (path.empty()) { LOG("ML_PLUGIN_DIR not set; using the defaults"); return; }
        FILE* f = fopen(path.c_str(), "r");
        if (!f)
        {
            if ((f = fopen(path.c_str(), "w"))) { fputs(kDefaultIni, f); fclose(f); }
            return;
        }
        char line[512];
        while (fgets(line, sizeof line, f))
        {
            char key[64]; float v;
            if (sscanf(line, " %63[^=; \t] = %f", key, &v) != 2 || !std::isfinite(v)) continue;
            if (!strcasecmp(key, "DistantLights")) lights = v != 0.0f;
            if (!strcasecmp(key, "DistantLightSize")) lightSize = std::clamp(v, 0.25f, 4.0f);
            if (!strcasecmp(key, "ViewDistance")) viewDistance = std::clamp(v, 0.0f, 3000.0f);
            if (!strcasecmp(key, "DrawDistance")) drawDistance = std::clamp(v, 1.0f, 5.0f);
            if (!strcasecmp(key, "DetailDistance")) detailDistance = std::clamp(v, 1.0f, 4.0f);
            if (!strcasecmp(key, "DistantLightShadows")) pools = v != 0.0f;
            if (!strcasecmp(key, "Searchlights")) searchlights = v != 0.0f;
            if (!strcasecmp(key, "DistantTraffic")) distantTraffic = std::clamp((int)v, 0, 2);
            if (!strcasecmp(key, "DistantCars")) distantCars = std::clamp((int)v, 0, 2000);
            if (!strcasecmp(key, "ShadowDistance")) shadowDistance = std::clamp(v, 1.0f, 8.0f);
        }
        fclose(f);
    }

    // The settings that apply only at the start: the lights' data and hooks, the traffic pool, the models' distances
    struct { bool lights; int distantTraffic, distantCars; float detailDistance; } atStart;

    // ---- SALodLights.dat ----
    struct DatLight
    {
        V3 offset; uint8_t r, g, b, a; float size, drawDistance; int blink, noDistance, searchlight;
        float poolSize, poolIntensity, poolDepth; uint8_t poolR, poolG, poolB;
    };
    std::unordered_map<int, std::vector<DatLight>> datLights;   // by model id; -2 = %additional_coronas
    bool catching;
    std::vector<void*> placed;

    std::string datText;     // read while the plugin loads; parsed when the models exist
    void ReadDat()
    {
        FILE* f = fopen(PluginFile("SALodLights.dat").c_str(), "r");
        if (!f) { LOG("SALodLights.dat not found next to the plugin; no distant lights"); return; }
        char buf[65536];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) datText.append(buf, n);
        fclose(f);
        LOG("SALodLights.dat: %zu bytes", datText.size());
    }

    void LoadDat()
    {
        datLights.clear();
        int model = -1, unknown = 0;
        for (size_t pos = 0; pos < datText.size();)
        {
            size_t end = datText.find('\n', pos);
            if (end == std::string::npos) end = datText.size();
            std::string text = datText.substr(pos, end - pos);
            pos = end + 1;
            char* line = text.data();
            line[strcspn(line, "\r")] = 0;
            char* p = line + strspn(line, " \t");
            if (!*p || *p == '#') continue;
            if (*p == '%')
            {
                p[strcspn(p, " \t")] = 0;
                model = -1;
                if (!strcmp(p, "%additional_coronas")) model = -2;
                else GetModelInfo(p + 1, &model);
                if (model == -1 && ++unknown <= 3) LOG("SALodLights.dat: %s is not a model", p);
                continue;
            }
            if (model == -1) continue;
            unsigned r, g, b, a, pr, pg, pb; DatLight l{}; char texture[25];
            float size, intensity, depth;
            const int fields = sscanf(p, "%u %u %u %u %f %f %f %f %f %d %d %d %24s %f %f %f %u %u %u", &r, &g, &b, &a,
                                      &l.offset.x, &l.offset.y, &l.offset.z, &l.size, &l.drawDistance, &l.blink,
                                      &l.noDistance, &l.searchlight, texture, &size, &intensity, &depth, &pr, &pg, &pb);
            if ((fields != 12 && fields != 19) || r > 255 || g > 255 || b > 255 || a > 255 || !std::isfinite(l.offset.x) || !std::isfinite(l.offset.y) ||
                !std::isfinite(l.offset.z) || !std::isfinite(l.size) || !std::isfinite(l.drawDistance))
                continue;
            l.r = r; l.g = g; l.b = b; l.a = a;
            // A light pool (the game's light shadow), as PC Project2DFX takes it: every pool in the dat uses shad_exp
            if (fields == 19 && texture[0] != '-' && std::isfinite(size) && size > 0.0f && size <= 30.0f &&
                std::isfinite(intensity) && intensity > 0.0f && intensity <= 255.0f && std::isfinite(depth) &&
                depth > 0.0f && depth <= 255.0f && pr <= 255 && pg <= 255 && pb <= 255 && !(pr > pg * 2 && pr > pb * 2))
            {
                l.poolSize = size; l.poolIntensity = intensity; l.poolDepth = depth;
                l.poolR = pr; l.poolG = pg; l.poolB = pb;
            }
            datLights[model].push_back(l);
        }
        LOG("SALodLights.dat (%zu bytes): lights for %zu models", datText.size(), datLights.size());
    }

    // ---- lamps ----
    struct Lamp
    {
        V3 pos; uint8_t r, g, b, a; float size, gameRange; int blink, noDistance;
        float poolSize, poolIntensity, poolDepth; uint8_t poolR, poolG, poolB;
        float searchlight;              // the object's height when the dat asks for a light cone, else 0
        float objectDistance;           // the dat's draw distance: a point light's radius when under 20 m
        int32_t entity = -1;            // into lastProcessed, -1 without an entity
        float gameFade = 0.0f;          // how far the game's own corona has eased in
        uint8_t trafficType = 2, trafficState = 3;
        bool Traffic() const { return size == .45f; }
    };
    std::vector<Lamp> lamps;
    std::mutex lampsMutex;

    // Lights are matched to the entities the game processes by the entity's position: a dummy and the object the game
    // makes from it share it.
    std::unordered_map<uint64_t, int32_t> entityKeys;
    std::vector<uint32_t> lastProcessed;
    uint32_t frame = 16;

    uint64_t Key(const V3& p)
    {
        auto q = [](float v) { return (uint64_t)((int64_t)std::lround(v * 16.0f) & 0x1FFFFF); };
        return q(p.x) | q(p.y) << 21 | q(p.z) << 42;
    }

    void AddLamp(const V3& pos, const DatLight& d, float drawDistance)
    {
        Lamp l{ pos, d.r, d.g, d.b, d.a, d.size, drawDistance, d.blink, d.noDistance, d.poolSize, d.poolIntensity,
                d.poolDepth, d.poolR, d.poolG, d.poolB, 0.0f, d.drawDistance };
        if (d.r >= 250 && d.g >= 100 && d.b <= 150) l.trafficState = 1;
        else if (d.r >= 250 && d.g < 100 && d.b == 0) l.trafficState = 2;
        else if (d.r == 0 && d.g >= 250 && d.b == 0) l.trafficState = 0;
        lamps.push_back(l);
    }

    void RegisterLamp(void* entity)
    {
        int model = ModelIndex(entity);
        auto it = datLights.find(model);
        if (it == datLights.end() || model < 0 || (size_t)model >= modelInfoCount || !modelInfoPtrs[model]) return;
        // A rotated instance has a matrix (right, up, at, pos at +0, +0x10, +0x20, +0x30); otherwise the placement's
        // heading turns it about z
        auto m = *(const float* const*)((const uint8_t*)entity + 0x18);
        auto e = (const float*)((const uint8_t*)entity + 8);          // placement: x, y, z, heading
        const V3 o = Pos(entity);
        if (o.x == 0.0f && o.y == 0.0f) return;
        const float c = cosf(e[3]), s = sinf(e[3]);
        // The object's bounding box height (CColModel at +0x30, its box min z +8, max z +0x14)
        auto col = *(const float* const*)((const uint8_t*)modelInfoPtrs[model] + 0x30);
        const float height = col ? col[5] - col[2] : 0.0f;
        auto [key, inserted] = entityKeys.try_emplace(Key(o), (int32_t)lastProcessed.size());
        if (!inserted) return;                  // already registered (a streamed IPL loaded again)
        lastProcessed.push_back(0);
        for (auto& d : it->second)
        {
            const V3& l = d.offset;
            V3 p = m ? V3{ o.x + m[0] * l.x + m[4] * l.y + m[8] * l.z, o.y + m[1] * l.x + m[5] * l.y + m[9] * l.z,
                           o.z + m[2] * l.x + m[6] * l.y + m[10] * l.z }
                     : V3{ o.x + l.x * c - l.y * s, o.y + l.x * s + l.y * c, o.z + l.z };
            // The game's lamp coronas reach 300 m (see ProcessLights)
            AddLamp(p, d, 300.0f);
            lamps.back().entity = key->second;
            if (d.searchlight) lamps.back().searchlight = (float)(int)height;
            if (lamps.back().Traffic()) lamps.back().trafficType = (uint8_t)FindTrafficLightType(entity);
        }
    }

    // ---- hooks ----
    void* (*LoadLevel_orig)(const char*);
    void* LoadLevel(const char* file)
    {
        // Called for default.dat and gta.dat. The instances placed from here to CMovingThings::Init are matched to
        // SALodLights.dat there, when every model is known.
        if (!catching) { lamps.clear(); entityKeys.clear(); lastProcessed.clear(); placed.clear(); catching = true; }
        return LoadLevel_orig(file);
    }

    void* (*LoadObjectInstance_orig)(void*, const char*);
    void* LoadObjectInstance(void* inst, const char* name)
    {
        void* entity = LoadObjectInstance_orig(inst, name);
        if (entity && catching) placed.push_back(entity);
        else if (entity && !datLights.empty())
        {
            // Streamed IPLs load their instances as the player moves
            std::lock_guard<std::mutex> lock(lampsMutex);
            RegisterLamp(entity);
        }
        return entity;
    }

    void InitDistantTraffic();
    void (*MovingThingsInit_orig)();
    void MovingThingsInit()
    {
        MovingThingsInit_orig();
        InitDistantTraffic();
        if (!startupLog.empty()) { LOG("start-up: %s", startupLog.c_str()); startupLog.clear(); }
        if (!catching) return;
        catching = false;
        LoadDat();
        size_t count = placed.size();
        for (void* e : placed) RegisterLamp(e);
        placed = {};
        auto it = datLights.find(-2);
        if (it != datLights.end())
            for (auto& d : it->second) AddLamp(d.offset, d, 0.0f);
        if (it != datLights.end()) datLights.erase(it);
        LOG("%zu distant lights on %zu of %zu objects", lamps.size(), lastProcessed.size(), count);
    }

    // The game's lamp coronas reach 300 m, so the distant ones hand over past it (LamppostsCoronaFarclpHook on PC).
    // C2dEffect: type at +0xc (0 = light), the light's corona far clip at +0x14; the model's effect count at +0x27.
    std::vector<uint8_t> farClipDone;
    void RaiseCoronaFarClip(void* entity)
    {
        const int model = ModelIndex(entity);
        if (model < 0 || (size_t)model >= modelInfoCount || !modelInfoPtrs[model]) return;
        if (farClipDone.empty()) farClipDone.resize(modelInfoCount);
        if (farClipDone[model]) return;
        farClipDone[model] = 1;
        void* mi = modelInfoPtrs[model];
        for (int i = 0, n = *((const uint8_t*)mi + 0x27); i < n; i++)
            if (auto fx = (uint8_t*)Get2dEffect(mi, i); fx && fx[0xc] == 0)
                *(float*)(fx + 0x14) = std::max(*(float*)(fx + 0x14), 300.0f);
    }

    void (*ProcessLights_orig)(void*);
    void ProcessLights(void* entity)
    {
        if (lights) RaiseCoronaFarClip(entity);
        if (!entityKeys.empty())
        {
            auto it = entityKeys.find(Key(Pos(entity)));
            if (it != entityKeys.end()) lastProcessed[it->second] = frame;
        }
        ProcessLights_orig(entity);
    }

    // Interior objects keep their draw distance (as on PC)
    bool InteriorModel(int id)
    {
        static const int16_t ranges[][2] = {
            { 910, 955 }, { 1327, 1572 }, { 1700, 1776 }, { 2360, 2872 }, { 2880, 2882 }, { 13590, 13667 },
            { 14383, 14495 }, { 14497, 14528 }, { 14530, 14540 }, { 14542, 14554 }, { 14556, 14556 },
            { 14558, 14614 }, { 14616, 14630 }, { 14632, 14633 }, { 14635, 14641 }, { 14643, 14643 },
            { 14650, 14657 }, { 14660, 14695 }, { 14699, 14728 }, { 14735, 14762 }, { 14764, 14765 },
            { 14770, 14856 }, { 14858, 14883 }, { 14885, 14898 }, { 14900, 14903 }, { 15025, 15043 },
            { 15046, 15064 }, { 18000, 18036 }, { 18038, 18075 }, { 18077, 18086 }, { 18088, 18092 },
            { 18094, 18095 }, { 18098, 18101 }, { 18104, 18105 }, { 18109, 18109 }, { 18112, 18112 } };
        for (auto& r : ranges)
            if (id >= r[0] && id <= r[1]) return true;
        return false;
    }

    // The IDE draw distance of the models ScaleDetail raised, 0 for the others
    std::vector<float> nativeDrawDistance;

    void ScaleDetail(const char* line)
    {
        int id;
        if (detailDistance == 1.0f || sscanf(line, "%d", &id) != 1 || id < 0 || (size_t)id >= modelInfoCount) return;
        if (nativeDrawDistance.empty()) nativeDrawDistance.resize(modelInfoCount);
        if (void* mi = modelInfoPtrs[id]; mi && !InteriorModel(id) && DrawDistance(mi) <= 300.0f)
        {
            nativeDrawDistance[id] = DrawDistance(mi);
            DrawDistance(mi) *= detailDistance;
        }
    }

    // Past 300 m (times the camera's LOD multiplier, CCamera +0xf4) the game takes an instance for a big building, a
    // LOD, and crashes in CStreaming::DeleteAllRwObjects when it is a dummy or an object. A raised model with no LOD
    // children (CEntity +0x58) stays what it was. (PC Project2DFX patches the same checks, ObjectDistance.hpp.)
    void (*SetupBigBuilding_orig)(void*);
    void SetupBigBuilding(void* entity)
    {
        const int model = ModelIndex(entity);
        if (*((const uint8_t*)entity + 0x58) == 0 && model >= 0 && (size_t)model < nativeDrawDistance.size() &&
            nativeDrawDistance[model] > 0.0f && nativeDrawDistance[model] * *(const float*)(camera + 0xf4) <= 300.0f)
            return;
        SetupBigBuilding_orig(entity);
    }

    // The renderer's 300 m for objects that are not LODs is a "mov wN, #0x43960000" (300.0f) in CRenderer::ScanWorld
    // (the sectors it scans), RequestObjectsInFrustum (the models it streams) and SetupEntityVisibility (which pushes an
    // object with a longer draw distance farther away). The instruction after it is intercepted and gets the new value
    // in wN. Found by its instructions inside each function, so it fails safe on any other code.
    struct ConstPatch { int reg; float value; };
    void SetConst(shadowhook_cpu_context_t* ctx, void* data)
    {
        auto p = (const ConstPatch*)data;
        uint32_t bits; memcpy(&bits, &p->value, 4);
        ctx->regs[p->reg] = bits;
    }

    // Patches the occurrence-th (0-based) "mov wN, #imm16, lsl #16" of the function that loads `from`
    bool PatchConst(const char* function, float from, int occurrence, ConstPatch* patch)
    {
        size_t size = 0;
        auto fn = (const uint32_t*)xdl_sym(g_game, function, &size);
        uint32_t bits; memcpy(&bits, &from, 4);
        if (!fn || size < 8 || (bits & 0xFFFF)) return false;
        int seen = 0;
        for (size_t i = 0; i + 1 < size / 4; i++)
            if ((fn[i] & 0xFFFFFFE0) == (0x52A00000 | (bits >> 16) << 5) && seen++ == occurrence)
            {
                patch->reg = fn[i] & 0x1F;
                if (shadowhook_intercept_instr_addr((void*)&fn[i + 1], SetConst, patch, SHADOWHOOK_INTERCEPT_DEFAULT)) return true;
                NOTE("%s: intercept failed: %s", function, shadowhook_to_errmsg(shadowhook_get_errno()));
                return false;
            }
        NOTE("%s: %g not found", function, from);
        return false;
    }

    ConstPatch scanRange, requestRange, noPush;
    void LiftNormalObjectCap()
    {
        const float range = 300.0f * detailDistance;
        scanRange.value = requestRange.value = range;
        noPush.value = INFINITY;
        if (!PatchConst("_ZN9CRenderer9ScanWorldEv", 300.0f, 0, &scanRange) ||
            !PatchConst("_ZN9CRenderer23RequestObjectsInFrustumEP11RwMatrixTagi", 300.0f, 0, &requestRange) ||
            !PatchConst("_ZN9CRenderer21SetupEntityVisibilityEP7CEntityRf", 300.0f, 1, &noPush))
            NOTE("the 300 m object cap is only partly lifted");
    }
    void* (*LoadObject_orig)(const char*);
    void* LoadObject(const char* line) { void* r = LoadObject_orig(line); ScaleDetail(line); return r; }
    void* (*LoadTimeObject_orig)(const char*);
    void* LoadTimeObject(const char* line) { void* r = LoadTimeObject_orig(line); ScaleDetail(line); return r; }

    // IPL streaming: CIplStore::LoadIpls marks the IPLs whose bounds (padded 200 m, 350 m if large) hold the streaming
    // position, then loads the marked ones and unloads the rest. With objects drawn past 300 m, the IPLs within that
    // range are marked too, so there is something to draw there (PC ObjectDistance.hpp, ExtendIplRequests).
    // The IplDef layout (0x34 bytes) and the CPool header are as on PC; LoadIpls walks the same fields.
    struct IplPool { uint8_t* objects; int8_t* flags; int size; };
    IplPool** iplPool;
    bool firstIplRequest;
    void ExtendIplRequests(const V3& pos)
    {
        const IplPool* pool = *iplPool;
        const float cap = 300.0f * detailDistance, fade = 20.0f;   // fade: the game's object fade width
        if (!pool || !pool->objects || !pool->flags || cap <= 300.0f || *currArea != 0 || *exitEnterState != 0) return;
        const V3 cam = Pos(camera);
        int added = 0;
        for (int slot = 1; slot < pool->size; slot++)
        {
            if (pool->flags[slot] < 0) continue;   // free slot
            uint8_t* def = pool->objects + slot * 0x34;
            const float minX = *(float*)def, maxY = *(float*)(def + 4), maxX = *(float*)(def + 8), minY = *(float*)(def + 12);
            const bool interior = def[0x2c], loaded = def[0x2d], noDynamic = def[0x2f], ignored = def[0x30], large = def[0x31];
            if (interior || noDynamic || ignored || !(minX <= maxX && minY <= maxY)) continue;   // also rejects NaN
            // Request before the fade ends, release a little farther out than that
            const float extra = std::max(0.0f, cap + fade + 100.0f + (loaded ? 50.0f : 0.0f) - (large ? 350.0f : 200.0f));
            auto inside = [&](const V3& p) { return p.x >= minX - extra && p.x <= maxX + extra && p.y >= minY - extra && p.y <= maxY + extra; };
            if ((inside(cam) || inside(pos)) && !def[0x2e]) { def[0x2e] = 1; added++; }   // requested
        }
        static int lastAdded = -1;
        if (added != lastAdded) LOG("IPL streaming: %d more IPLs in range", lastAdded = added);
    }
    // The first SetIplsRequired in LoadIpls gets the streaming position (pushed ahead of a moving vehicle)
    void (*SetIplsRequired_orig)(const V3*, int);
    void SetIplsRequired(const V3* pos, int area)
    {
        SetIplsRequired_orig(pos, area);
        if (firstIplRequest) { firstIplRequest = false; ExtendIplRequests(*pos); }
    }
    void (*LoadIpls_orig)(V3, bool);
    void LoadIpls(V3 pos, bool force) { firstIplRequest = true; LoadIpls_orig(pos, force); firstIplRequest = false; }

    // View and draw distance: added to the timecycle's values after the game works them out, taken off again before
    struct { float far, fog, lod, drawDistance; bool set; } applied;
    float currentView;
    void (*TimeCycleUpdate_orig)();
    void TimeCycleUpdate()
    {
        if (applied.set)
        {
            if (Colour(0x50) == applied.far) Colour(0x50) -= currentView;
            if (Colour(0x54) == applied.fog) Colour(0x54) -= currentView;
            if (Colour(0xa8) == applied.lod) Colour(0xa8) /= applied.drawDistance;
            applied.set = false;
        }
        TimeCycleUpdate_orig();
        float far = Colour(0x50);
        if (!ExteriorView() || !std::isfinite(far) || far <= 1.0f) { currentView = 0.0f; return; }
        // Eased, so leaving an interior doesn't pop the horizon out
        float dt = std::clamp(*timeStep / 50.0f, 0.0f, 0.1f);
        if (currentView == 0.0f) currentView = viewDistance;
        currentView += (viewDistance - currentView) * (1.0f - expf(-3.0f * dt));
        if (fabsf(currentView - viewDistance) < 0.1f) currentView = viewDistance;
        Colour(0x50) += currentView;
        Colour(0x54) += currentView;
        Colour(0xa8) *= drawDistance;
        applied = { Colour(0x50), Colour(0x54), Colour(0xa8), drawDistance, true };
    }

    // ---- distant light rendering (CLODLights::RegisterLODLights and RenderBuffered on PC, as one pass) ----
    // The game's traffic light coronas reach this far (50 m in the game, see TrafficRange)
    const float kTrafficRange = 550.0f;

    float Pulse(uint32_t time, uint32_t on, uint32_t off)
    {
        uint32_t phase = time % (on + off);
        if (phase >= on) return 0.0f;
        float fade = std::clamp(std::min((float)phase, (float)(on - phase)) / std::min(500.0f, on * .5f), 0.0f, 1.0f);
        return fade * fade * (3.0f - 2.0f * fade);
    }

    struct LightTime { bool night; float nightAlpha, lampFade; };
    LightTime GetLightTime()
    {
        const int hours = *clockHours, minutes = *clockMinutes, nTime = hours * 60 + minutes;
        const bool night = hours >= 20 || hours < 7;
        // Distant look: on from 20:00, full 21:00 to 03:00, off at 07:00
        const float nightAlpha = !night ? 0.0f : nTime >= 20 * 60 ? std::clamp((15.0f / 16.0f) * nTime - 1095.0f, 0.0f, 255.0f) / 255.0f
                               : nTime < 3 * 60 ? 1.0f : std::clamp((-15.0f / 16.0f) * nTime + 424.0f, 0.0f, 255.0f) / 255.0f;
        // The game's lamps follow the day/night balance
        const float m = (float)nTime;
        const float lampFade = m < 360 ? 1.0f : m < 420 ? (420 - m) / 60 : m < 1200 ? 0.0f : m >= 1260 ? 1.0f : 1.0f - (1260 - m) / 60;
        return { night, nightAlpha, lampFade };
    }

    float Blinking(const Lamp& lamp, uint32_t time)
    {
        if (lamp.blink == 1) return Pulse(time, 500, 500);
        if (lamp.blink >= 2 && lamp.blink <= 7)
        {
            uint32_t on = (lamp.blink - 1) * 1000, off = lamp.blink == 7 ? 4000 : on;
            return Pulse(time, on, off);
        }
        return 1.0f;
    }

    // ---- point lights and light pools, while the game processes the world (CMovingThings::Update) ----
    void AddWorldLights()
    {
        std::lock_guard<std::mutex> lock(lampsMutex);
        if (!lights || lamps.empty() || *currArea != 0) return;
        const auto [night, nightAlpha, lampFade] = GetLightTime();
        if (!night && lampFade <= 0.0f) return;
        const V3 cam = Pos(camera);
        const uint32_t time = *timeMs;

        // Point lights for the lights whose NoDistance is 2 or more (2 = an ordinary point light), as on PC
        for (auto& lamp : lamps)
        {
            if (lamp.noDistance < 2) continue;
            const float dx = cam.x - lamp.pos.x, dy = cam.y - lamp.pos.y, dz = cam.z - lamp.pos.z;
            const float distance = sqrtf(dx * dx + dy * dy + dz * dz);
            if (distance > 22.0f) continue;
            const float radius = lamp.objectDistance < 20.0f ? lamp.objectDistance : lamp.size * 10.0f;
            const float distMult = 0.5f + distance / 150.0f * 0.5f;
            const float size = 1.75f * lamp.size * 0.5f * lightSize;
            const float radiusAlpha = size > 1.0f ? std::clamp(1.0f / (0.75f * size + 0.25f), 0.3f, 1.0f) : 1.0f;
            const float k = std::clamp(nightAlpha * (lamp.a / 255.0f) * distMult * radiusAlpha * Blinking(lamp, time), 0.0f, 1.0f) / 255.0f;
            if (k > 0.0f)
                AddPointLight((uint8_t)(lamp.noDistance - 2), lamp.pos, V3{ 0.0f, 0.0f, -1.0f }, radius,
                              lamp.r * k, lamp.g * k, lamp.b * k, 0, false, nullptr);
        }

        // Light pools. The game on Android draws none for its lamps; PC Project2DFX keeps the game's within 40 m times
        // ShadowDistance and draws farther ones with a shader. Here the nearest ones go to the game's static shadows,
        // which lie on the ground like the game's own (48 slots, shared with the game: a few are left to it).
        if (!pools || !*shadowExplosionTex) return;
        const float range = 40.0f * shadowDistance;
        const float colourScale = std::max(0.0f, Colour(0x44) * 0.1f) * (2.0f / 256.0f) * lampFade;
        if (colourScale <= 0.0f) return;
        static std::vector<std::pair<float, uint32_t>> near;
        near.clear();
        for (uint32_t i = 0; i < lamps.size(); i++)
        {
            const Lamp& lamp = lamps[i];
            if (lamp.poolSize <= 0.0f || lamp.entity < 0 || lamp.blink || lamp.Traffic()) continue;
            const float dx = cam.x - lamp.pos.x, dy = cam.y - lamp.pos.y;
            const float d2 = dx * dx + dy * dy;
            if (d2 < range * range) near.push_back({ d2, i });
        }
        const size_t count = std::min<size_t>(near.size(), 32);
        std::partial_sort(near.begin(), near.begin() + count, near.end());
        for (size_t n = 0; n < count; n++)
        {
            Lamp& lamp = lamps[near[n].second];
            const float c = colourScale * lamp.poolIntensity;
            V3 pos = lamp.pos;
            // 40 m, as the game passes it: StoreStaticShadow scales it by ShadowDistance
            StoreStaticShadow(0x2DF0000000000000ull | near[n].second, 2, *shadowExplosionTex, &pos, lamp.poolSize, 0.0f,
                              0.0f, -lamp.poolSize, 128, (uint8_t)std::min(255.0f, lamp.poolR * c),
                              (uint8_t)std::min(255.0f, lamp.poolG * c), (uint8_t)std::min(255.0f, lamp.poolB * c),
                              lamp.poolDepth, 1.0f, 40.0f, false, 0.0f);
        }
    }

    void RenderLights()
    {
        ++frame;
        std::lock_guard<std::mutex> lock(lampsMutex);
        if (!lights || lamps.empty() || *currArea != 0 || !coronaTexture[0]) return;

        const auto [night, nightAlpha, lampFade] = GetLightTime();
        const bool lampsOn = night || lampFade > 0.0f;
        const float fovScale = *fov > 1.0f ? 70.0f / *fov : 1.0f;
        const float spriteBrightness = std::max(0.0f, Colour(0x44) * 0.1f), spriteSize = Colour(0x40) * 0.1f;
        const float gameStep = std::clamp(*timeStep * 15.0f / 255.0f, 0.0f, 1.0f);
        const float farClip = Colour(0x50), farClipSq = farClip * farClip;
        const uint32_t time = *timeMs;
        const uint8_t phases[2] = { LightForCars1(), LightForCars2() };
        const V3 cam = Pos(camera);
        // Scene.camera->frameBuffer's size, as CCoronas::Render reads it
        auto fb = *(const uint8_t* const*)(*(const uint8_t* const*)(scene + 8) + 0x80);
        const float screenW = (float)*(const int*)(fb + 0x18), screenH = (float)*(const int*)(fb + 0x1c);
        const float fog = *foggyness;
        const float radiusMult = 0.5f * lightSize;           // the game's light size times DistantLightSize

        // As CCoronas::Render sets them; the raster is left set, as the game does
        uint64_t saved[5] = {};
        const int states[5] = { 6, 8, 10, 11, 12 };         // z test, z write, src blend, dst blend, vertex alpha
        for (int i = 0; i < 5; i++) RwRenderStateGet(states[i], &saved[i]);
        RwRenderStateSet(8, (void*)0);
        RwRenderStateSet(12, (void*)1);
        RwRenderStateSet(10, (void*)2);
        RwRenderStateSet(11, (void*)2);
        RwRenderStateSet(6, (void*)1);
        RwRenderStateSet(1, *(void**)coronaTexture[0]);

        for (auto& lamp : lamps)
        {
            const bool traffic = lamp.Traffic();
            if (!lampsOn && !traffic) continue;
            if (lamp.pos.z < -15.0f || lamp.pos.z > 1030.0f) continue;

            const bool hasGame = lamp.entity >= 0 && !lamp.noDistance;
            const bool gameActive = hasGame && frame - lastProcessed[lamp.entity] <= 1;
            if (hasGame) lamp.gameFade = std::clamp(lamp.gameFade + (gameActive ? gameStep : -gameStep), 0.0f, 1.0f);

            const float dx = cam.x - lamp.pos.x, dy = cam.y - lamp.pos.y, dz = cam.z - lamp.pos.z;
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (!lamp.noDistance && distSq >= farClipSq) continue;
            const float distance = sqrtf(distSq);

            const float range = traffic ? kTrafficRange : lamp.gameRange;
            if (hasGame && lamp.gameFade >= 1.0f && range > 0.0f && distance < range * 0.5f) continue;

            float farFade = 1.0f;
            if (!lamp.noDistance && distance > farClip - 100.0f) farFade = std::clamp((farClip - distance) / 100.0f, 0.0f, 1.0f);

            // Up to two coronas: the game's star look near its range, the distant one beyond
            struct { float r, g, b, alpha, size; } sprites[2]; int count = 0;
            if (traffic)
            {
                const uint8_t phase = phases[lamp.trafficType == 1 ? 0 : 1];
                if (phase >= 3 || phase != lamp.trafficState) continue;
                static const float tc[3][3] = { { 0, 255, 0 }, { 255, 128, 0 }, { 255, 0, 0 } };
                const float k = 0.7f * spriteBrightness;
                sprites[count++] = { tc[phase][0] * k, tc[phase][1] * k, tc[phase][2] * k, farFade, 1.75f * spriteSize * fovScale };
            }
            else
            {
                const float blinking = Blinking(lamp, time);
                const float t = hasGame && range > 0.0f ? std::clamp((distance - range) / range, 0.0f, 1.0f) : 1.0f;
                const float from = hasGame ? range : 0.0f;
                // Slightly larger with distance: 1x at the handover, 4x at 1000 m
                float grow = 1.0f;
                if (from < 1000.0f) grow = std::clamp(1.0f + 3.0f * (distance - from) / (1000.0f - from), 1.0f, 4.0f);
                const float distantSize = 1.75f * grow * lamp.size * radiusMult;
                const float gameSize = lamp.size * fovScale;
                const float size = gameSize + (distantSize - gameSize) * t;
                // Dimmer near and brighter far, larger coronas proportionally dimmer
                const float d = distance - from;
                float distMult = 0.5f + std::clamp(d / 150.0f, 0.0f, 1.0f) * 0.5f;
                if (d > 150.0f) distMult = 1.0f + std::clamp((d - 150.0f) / 900.0f, 0.0f, 1.0f) * 3.0f;
                const float radiusAlpha = distantSize > 1.0f ? std::clamp(1.0f / (0.75f * distantSize + 0.25f), 0.3f, 1.0f) : 1.0f;
                const float distantAlpha = nightAlpha * (lamp.a / 255.0f) * distMult * radiusAlpha;
                if (t < 1.0f)
                    sprites[count++] = { lamp.r * spriteBrightness, lamp.g * spriteBrightness, lamp.b * spriteBrightness,
                                         lampFade * farFade * blinking * (1.0f - t), size };
                if (t > 0.0f)
                    sprites[count++] = { (float)lamp.r, (float)lamp.g, (float)lamp.b, distantAlpha * farFade * blinking * t, size };
            }

            // Pulled toward the camera like the game's coronas
            const float pull = traffic ? 1.5f : 0.8f;
            V3 world = lamp.pos;
            if (distance > 0.0f)
            {
                const float k = pull / distance;
                world = { lamp.pos.x + dx * k, lamp.pos.y + dy * k, lamp.pos.z + dz * k };
            }
            V3 screen; float w, h;
            if (!CalcScreenCoors(world, &screen, &w, &h, true, true) || screen.z > farClip) continue;
            // CalcScreenCoors only rejects lights behind the camera or past the far plane
            const float margin = 4.0f * std::max(sprites[0].size, sprites[count - 1].size) * w;
            if (screen.x < -margin || screen.y < -margin || screen.x > screenW + margin || screen.y > screenH + margin) continue;

            // Fades over the second half of the far clip; the game's corona of this light fills its own range
            const float half = farClip * 0.5f;
            float fade = screen.z > half ? 1.0f - (screen.z - half) / half : 1.0f;
            if (hasGame && lamp.gameFade > 0.0f && range > 0.0f)
            {
                const float gameHalf = range * 0.5f;
                const float game = screen.z < gameHalf ? 1.0f : std::max(0.0f, 1.0f - (screen.z - gameHalf) / gameHalf);
                fade *= 1.0f - lamp.gameFade * game;
            }
            const float fogMult = std::min(40.0f, screen.z) * fog * 0.025f + 1.0f;
            for (int i = 0; i < count; i++)
            {
                auto& s = sprites[i];
                const int intensity = (int)(std::clamp(s.alpha, 0.0f, 1.0f) * 255.0f * fade);
                if (intensity <= 0 || s.size * h < 0.35f) continue;
                RenderSprite(screen.x, screen.y, screen.z, s.size * w, s.size * h * fogMult,
                             (uint8_t)std::clamp(s.r / fogMult, 0.0f, 255.0f), (uint8_t)std::clamp(s.g / fogMult, 0.0f, 255.0f),
                             (uint8_t)std::clamp(s.b / fogMult, 0.0f, 255.0f), (int16_t)intensity, 20.0f / screen.z, 0.0f, 0xff);
            }
        }
        FlushSpriteBuffer();
        for (int i = 0; i < 5; i++) RwRenderStateSet(states[i], (void*)saved[i]);
    }

    // ---- searchlights: a light cone under the lamps the dat marks (SearchLightCone.ixx on PC) ----
    // RxObjSpace3DVertex: position +0, normal +0xc, colour (RwRGBA) +0x18, u, v; 36 bytes (as CHeli::SearchLightCone)
    struct Im3DVertex { V3 pos, normal; uint8_t r, g, b, a; float u, v; };
    static_assert(sizeof(Im3DVertex) == 36);

    void SearchLightCone(V3 start, V3 end, float targetRadius, float baseRadius, const Lamp& lamp, float alpha)
    {
        constexpr int kSteps = 64;
        static Im3DVertex verts[(kSteps + 1) * 2];
        static uint16_t indices[kSteps * 6];
        static float vis[(kSteps + 1) * 2], gradient[(kSteps + 1) * 2];
        auto norm = [](V3 v) { float l = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z); return l > 0 ? V3{ v.x / l, v.y / l, v.z / l } : v; };
        auto cross = [](V3 a, V3 b) { return V3{ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; };
        const V3 a = norm({ end.x - start.x, end.y - start.y, end.z - start.z });
        end = { end.x + a.x * 3.0f, end.y + a.y * 3.0f, end.z + a.z * 3.0f };
        const V3 farPoint{ start.x + a.x * 100.0f, start.y + a.y * 100.0f, start.z + a.z * 100.0f };
        const V3 cam = Pos(camera);
        const V3 camDir = norm({ cam.x - start.x, cam.y - start.y, cam.z - start.z });
        const V3 out = norm(cross(a, { 0.0f, 0.0f, 1.0f })), perp = norm(cross(out, a));
        int nv = 0, ni = 0; float maxCos = 0.0f;
        for (int step = 0; step <= kSteps; ++step)
        {
            const float angle = step * (2.0f * 3.1415926535f / kSteps), sn = sinf(angle), cs = cosf(angle);
            const V3 dir{ out.x * sn + perp.x * cs, out.y * sn + perp.y * cs, out.z * sn + perp.z * cs };
            const V3 base{ start.x + dir.x * baseRadius, start.y + dir.y * baseRadius, start.z + dir.z * baseRadius };
            const V3 target{ farPoint.x + dir.x * targetRadius, farPoint.y + dir.y * targetRadius, farPoint.z + dir.z * targetRadius };
            const float t = (base.z - end.z) / (base.z - target.z);
            V3 e{ base.x + (target.x - base.x) * t, base.y + (target.y - base.y) * t, base.z + (target.z - base.z) * t };
            const float dx = e.x - base.x, dy = e.y - base.y, dz = e.z - base.z, len2 = dx * dx + dy * dy + dz * dz;
            if (len2 > 10000.0f) { const float k = 100.0f / sqrtf(len2); e = { base.x + dx * k, base.y + dy * k, base.z + dz * k }; }
            verts[nv] = { base }; verts[nv + 1] = { e };
            const V3 ray = norm({ base.x - start.x, base.y - start.y, base.z - start.z });
            const float dot = fabsf(ray.x * camDir.x + ray.y * camDir.y + ray.z * camDir.z), cos2 = dot * dot;
            maxCos = std::max(maxCos, cos2);
            vis[nv] = vis[nv + 1] = cos2;
            // Full at the lamp, gone half way down the cone
            const float progress = std::clamp((base.z - e.z) / (start.z - end.z), 0.0f, 1.0f);
            gradient[nv] = 1.0f; gradient[nv + 1] = std::max(0.0f, 1.0f - progress * 2.0f);
            if (step != kSteps)
            {
                indices[ni++] = nv; indices[ni++] = nv + 3; indices[ni++] = nv + 1;
                if (baseRadius > 0.0f) { indices[ni++] = nv; indices[ni++] = nv + 2; indices[ni++] = nv + 3; }
            }
            nv += 2;
        }
        const float scale = alpha / (maxCos > 0.0f ? maxCos : 1.0f), base = alpha * 0.15f + 0.1f;
        for (int i = 0; i < nv; i++)
        {
            const float k = std::min(1.0f, vis[i] * base * scale * gradient[i]);
            verts[i].r = (uint8_t)(lamp.r * k); verts[i].g = (uint8_t)(lamp.g * k); verts[i].b = (uint8_t)(lamp.b * k);
            verts[i].a = (uint8_t)(255.0f * k);
        }
        if (ni && Im3DTransform(verts, nv, nullptr, 0x18))   // rwIM3D_VERTEXRGBA | rwIM3D_VERTEXXYZ
        {
            Im3DRenderIndexed(3, indices, ni);                // rwPRIMTYPETRILIST
            Im3DEnd();
        }
    }

    void RenderSearchlights()
    {
        std::lock_guard<std::mutex> lock(lampsMutex);
        if (!searchlights || lamps.empty() || *currArea != 0 || !GetLightTime().night) return;
        const V3 cam = Pos(camera);
        // z test on, z write off, additive, no texture, no fog, no culling; restored after
        const int states[8] = { 1, 6, 8, 10, 11, 12, 14, 20 };
        const uintptr_t values[8] = { 0, 1, 0, 2, 2, 1, 0, 1 };
        uint64_t saved[8] = {};
        bool set = false;
        for (const Lamp& lamp : lamps)
        {
            if (!lamp.searchlight) continue;
            const float dx = cam.x - lamp.pos.x, dy = cam.y - lamp.pos.y, dz = cam.z - lamp.pos.z;
            const float d = sqrtf(dx * dx + dy * dy + dz * dz);
            // Shown from 45 to 300 m, faded in to 65 m and out from 280 m
            if (d < 45.0f || d > 300.0f) continue;
            float t = d < 65.0f ? (d - 45.0f) / 20.0f : d > 280.0f ? (300.0f - d) / 20.0f : 1.0f;
            const float visibility = t * t * (3.0f - 2.0f * t) * 0.4f;
            if (visibility < 0.01f) continue;
            V3 end = lamp.pos; end.z -= lamp.searchlight;
            V3 s1, s2; float w, h;
            if (!CalcScreenCoors(lamp.pos, &s1, &w, &h, true, true) && !CalcScreenCoors(end, &s2, &w, &h, true, true)) continue;
            if (!set)
            {
                for (int i = 0; i < 8; i++) { RwRenderStateGet(states[i], &saved[i]); RwRenderStateSet(states[i], (void*)values[i]); }
                set = true;
            }
            SearchLightCone(lamp.pos, end, std::min(8.0f * lamp.searchlight, 90.0f), lamp.size / 6.0f, lamp, visibility);
        }
        if (set)
            for (int i = 0; i < 8; i++) RwRenderStateSet(states[i], (void*)saved[i]);
    }

#include "DistantCars.inl"

    void InitDistantTraffic()
    {
        traffic.Clear();
        traffic.Reserve((size_t)distantCars);
    }

    // The distant cars' and boats' lamps, as the game draws a corona
    void RenderCarCoronas()
    {
        if (carCoronas.empty() || !coronaTexture[0]) return;
        uint64_t saved[5] = {};
        const int states[5] = { 6, 8, 10, 11, 12 };
        for (int i = 0; i < 5; i++) RwRenderStateGet(states[i], &saved[i]);
        RwRenderStateSet(8, (void*)0);
        RwRenderStateSet(12, (void*)1);
        RwRenderStateSet(10, (void*)2);
        RwRenderStateSet(11, (void*)2);
        RwRenderStateSet(6, (void*)1);
        RwRenderStateSet(1, *(void**)coronaTexture[0]);
        const float farClip = Colour(0x50), fog = *foggyness;
        for (const auto& c : carCoronas)
        {
            V3 screen; float w, h;
            if (!CalcScreenCoors(c.pos, &screen, &w, &h, true, true) || screen.z > farClip) continue;
            const float fogMult = std::min(40.0f, screen.z) * fog * 0.025f + 1.0f;
            RenderSprite(screen.x, screen.y, screen.z, c.size * w, c.size * h * fogMult, (uint8_t)(c.r / fogMult),
                         (uint8_t)(c.g / fogMult), (uint8_t)(c.b / fogMult), c.a, 20.0f / screen.z, 0.0f, 0xff);
        }
        FlushSpriteBuffer();
        for (int i = 0; i < 5; i++) RwRenderStateSet(states[i], (void*)saved[i]);
    }

    void (*MovingThingsRender_orig)();
    void MovingThingsRender()
    {
        MovingThingsRender_orig();
        auto fb = *(const uint8_t* const*)(*(const uint8_t* const*)(scene + 8) + 0x80);
        RenderDistantTraffic((float)*(const int*)(fb + 0x18), (float)*(const int*)(fb + 0x1c));
        RenderLights();
        RenderCarCoronas();
        RenderSearchlights();
    }

    void (*MovingThingsUpdate_orig)();
    void MovingThingsUpdate() { MovingThingsUpdate_orig(); AddWorldLights(); UpdateDistantTraffic(); }

    // ---- shadow distance: the range of every static shadow (the game passes 40 m), as PC scales the game's 40 ----
    decltype(StoreStaticShadow) StoreStaticShadow_orig;
    bool StoreStaticShadowScaled(uint64_t id, uint8_t type, void* tex, V3* pos, float fx, float fy, float sx, float sy,
                                 int16_t intensity, uint8_t r, uint8_t g, uint8_t b, float z, float scale, float drawDistance,
                                 bool temporary, float up)
    {
        return StoreStaticShadow_orig(id, type, tex, pos, fx, fy, sx, sy, intensity, r, g, b, z, scale,
                                      drawDistance * shadowDistance, temporary, up);
    }

    // ---- sun: its core and corona grow with the far clip, so they keep their size when the view distance moves the
    // sun out (ViewDistance::sunCore and sunCorona on PC). CColourSet +0x3c is the sun size DoSunAndMoon reads. ----
    void (*DoSunAndMoon_orig)();
    void DoSunAndMoon()
    {
        if (!applied.set || applied.far <= currentView) { DoSunAndMoon_orig(); return; }
        float& size = Colour(0x3c);
        const float native = size, scaled = native * applied.far / (applied.far - currentView);
        size = scaled;
        DoSunAndMoon_orig();
        if (size == scaled) size = native;
    }

    bool BuildIdMatches()
    {
        bool match = false;
        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) -> int {
            if (!info->dlpi_name || !strstr(info->dlpi_name, "libGame.so")) return 0;
            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                auto p = (const uint8_t*)(info->dlpi_addr + ph.p_vaddr), end = p + ph.p_memsz;
                while (p + 12 <= end)
                {
                    auto n = (const ElfW(Nhdr)*)p;
                    auto name = p + 12, desc = name + ((n->n_namesz + 3) & ~3u);
                    if (n->n_type == NT_GNU_BUILD_ID && n->n_descsz == sizeof(kBuildId))
                        *(bool*)out = memcmp(desc, kBuildId, sizeof(kBuildId)) == 0;
                    p = desc + ((n->n_descsz + 3) & ~3u);
                }
            }
            return 1;
        }, &match);
        return match;
    }

    // The traffic light corona's far clip, 50 m, is "mov w8, #0x42480000; ...; fmov s1, w8" before
    // CCoronas::RegisterCorona in CTrafficLights::DisplayActualLight. The fmov is intercepted and given 550 m (PC patches
    // the same constant). Found by its instructions inside the function, so it fails safe on any other code.
    void TrafficRange(shadowhook_cpu_context_t* ctx, void*)
    {
        float range = kTrafficRange;
        memcpy(&ctx->regs[8], &range, 4);
    }

    bool PatchTrafficRange()
    {
        size_t size = 0;
        auto fn = (const uint32_t*)xdl_sym(g_game, "_ZN14CTrafficLights18DisplayActualLightEP7CEntity", &size);
        if (!fn || !size) return false;
        const uint32_t* found = nullptr; int count = 0;
        for (size_t i = 0; i + 1 < size / 4; i++)
            if (fn[i] == 0x52A84908)                         // mov w8, #0x42480000 (50.0f)
                for (size_t j = i + 1; j < std::min(size / 4, i + 8); j++)
                    if (fn[j] == 0x1E270101) { found = &fn[j]; count++; break; }   // fmov s1, w8
        if (count != 1) { NOTE("traffic light corona range not found (%d)", count); return false; }
        if (!shadowhook_intercept_instr_addr((void*)found, TrafficRange, nullptr, SHADOWHOOK_INTERCEPT_DEFAULT))
        {
            NOTE("traffic light range intercept failed: %s", shadowhook_to_errmsg(shadowhook_get_errno()));
            return false;
        }
        return true;
    }

    template<class F> bool Hook(const char* name, F* repl, F** orig)
    {
        if (shadowhook_hook_sym_name(kGame, name, (void*)repl, (void**)orig)) return true;
        NOTE("%s hook failed: %s", name, shadowhook_to_errmsg(shadowhook_get_errno()));
        return false;
    }
}

// Run by a static object, after this file's globals are constructed (an ELF constructor may run before them)
static void Project2DFXInit()
{
    if (!BuildIdMatches()) { LOG("not GTA SA 2.11 arm64; doing nothing"); return; }
    g_game = xdl_open(kGame, XDL_DEFAULT);
    if (!g_game) { LOG("libGame.so not loaded"); return; }

    size_t ptrsSize = 0;
    modelInfoPtrs = (void**)xdl_sym(g_game, "_ZN10CModelInfo16ms_modelInfoPtrsE", &ptrsSize);
    modelInfoCount = ptrsSize / sizeof(void*);
    colours = sym<uint8_t*>("_ZN10CTimeCycle16m_CurrentColoursE");
    clockHours = sym<uint8_t*>("_ZN6CClock18ms_nGameClockHoursE");
    clockMinutes = sym<uint8_t*>("_ZN6CClock20ms_nGameClockMinutesE");
    timeMs = sym<uint32_t*>("_ZN6CTimer22m_snTimeInMillisecondsE");
    timeStep = sym<float*>("_ZN6CTimer12ms_fTimeStepE");
    fov = sym<float*>("_ZN5CDraw7ms_fFOVE");
    foggyness = sym<float*>("_ZN8CWeather9FoggynessE");
    underWaterness = sym<float*>("_ZN8CWeather14UnderWaternessE");
    currArea = sym<int*>("_ZN5CGame8currAreaE");
    exitEnterState = sym<int*>("_ZN17CEntryExitManager17ms_exitEnterStateE");
    camera = sym<uint8_t*>("TheCamera");
    scene = sym<uint8_t*>("Scene");
    coronaTexture = sym<void**>("gpCoronaTexture");
    GetModelInfo = sym<decltype(GetModelInfo)>("_ZN10CModelInfo12GetModelInfoEPKcPi");
    FindTrafficLightType = sym<decltype(FindTrafficLightType)>("_ZN14CTrafficLights20FindTrafficLightTypeEP7CEntity");
    LightForCars1 = sym<decltype(LightForCars1)>("_ZN14CTrafficLights20LightForCars1_VisualEv");
    LightForCars2 = sym<decltype(LightForCars2)>("_ZN14CTrafficLights20LightForCars2_VisualEv");
    CalcScreenCoors = sym<decltype(CalcScreenCoors)>("_ZN7CSprite15CalcScreenCoorsERK5RwV3dPS0_PfS4_bb");
    RenderSprite = sym<decltype(RenderSprite)>("_ZN7CSprite40RenderBufferedOneXLUSprite_Rotate_AspectEfffffhhhsffh");
    FlushSpriteBuffer = sym<decltype(FlushSpriteBuffer)>("_ZN7CSprite17FlushSpriteBufferEv");
    RwRenderStateSet = sym<decltype(RwRenderStateSet)>("_Z16RwRenderStateSet13RwRenderStatePv");
    RwRenderStateGet = sym<decltype(RwRenderStateGet)>("_Z16RwRenderStateGet13RwRenderStatePv");
    AddPointLight = sym<decltype(AddPointLight)>("_ZN12CPointLights8AddLightEh7CVectorS0_ffffhbP7CEntity");
    StoreStaticShadow = sym<decltype(StoreStaticShadow)>("_ZN8CShadows17StoreStaticShadowEyhP9RwTextureP7CVectorffffshhhfffbf");
    Get2dEffect = sym<decltype(Get2dEffect)>("_ZN14CBaseModelInfo11Get2dEffectEi");
    Im3DTransform = sym<decltype(Im3DTransform)>("_Z15RwIm3DTransformP18RxObjSpace3DVertexjP11RwMatrixTagj");
    Im3DRenderIndexed = sym<decltype(Im3DRenderIndexed)>("_Z28RwIm3DRenderIndexedPrimitive15RwPrimitiveTypePti");
    Im3DEnd = sym<decltype(Im3DEnd)>("_Z9RwIm3DEndv");
    shadowExplosionTex = sym<void**>("gpShadowExplosionTex");
    Paths::paths = sym<uint8_t*>("ThePaths");
    MakeRequestForNodesToBeLoaded = sym<decltype(MakeRequestForNodesToBeLoaded)>("_ZN9CPathFind29MakeRequestForNodesToBeLoadedEffff");
    carDensity = sym<float*>("_ZN8CCarCtrl20CarDensityMultiplierE");
    rain = sym<float*>("_ZN8CWeather4RainE");
    vehiclePool = sym<void**>("_ZN6CPools15ms_pVehiclePoolE");
    FindGroundZ = sym<decltype(FindGroundZ)>("_ZN6CWorld21FindGroundZFor3DCoordEfffPbPP7CEntity");
    WaterLevelNoWaves = sym<decltype(WaterLevelNoWaves)>("_ZN11CWaterLevel20GetWaterLevelNoWavesEfffPfS0_S0_");

    void* needed[] = { modelInfoPtrs, colours, clockHours, clockMinutes, timeMs, timeStep, fov, foggyness, underWaterness,
                       currArea, exitEnterState, camera, scene, coronaTexture, (void*)GetModelInfo, (void*)FindTrafficLightType,
                       (void*)LightForCars1, (void*)LightForCars2, (void*)CalcScreenCoors, (void*)RenderSprite, (void*)FlushSpriteBuffer, (void*)RwRenderStateSet, (void*)RwRenderStateGet,
                       (void*)AddPointLight, (void*)StoreStaticShadow, (void*)Get2dEffect, (void*)Im3DTransform,
                       (void*)Im3DRenderIndexed, (void*)Im3DEnd, shadowExplosionTex, Paths::paths,
                       (void*)MakeRequestForNodesToBeLoaded, carDensity, rain, vehiclePool, (void*)FindGroundZ,
                       (void*)WaterLevelNoWaves };
    for (void* p : needed)
        if (!p) { NOTE("a game symbol is missing; doing nothing"); return; }

    if (const char* dir = getenv("ML_PLUGIN_DIR")) pluginDir = dir;
    LoadConfig(PluginFile("SALodLights.ini"));
    atStart = { lights, distantTraffic, distantCars, detailDistance };
    if (lights) ReadDat();
    NOTE("lights %d (size %.2f, pools %d, searchlights %d), view +%.0f m, draw x%.2f, detail x%.2f, shadows x%.2f", lights,
        lightSize, pools, searchlights, viewDistance, drawDistance, detailDistance, shadowDistance);
    NOTE("distant traffic %d (%d cars)", distantTraffic, distantCars);

    if (lights)
    {
        Hook("_ZN11CFileLoader9LoadLevelEPKc", LoadLevel, &LoadLevel_orig);
        Hook("_ZN11CFileLoader18LoadObjectInstanceEP19CFileObjectInstancePKc", LoadObjectInstance, &LoadObjectInstance_orig);
        Hook("_ZN7CEntity22ProcessLightsForEntityEv", ProcessLights, &ProcessLights_orig);
        PatchTrafficRange();
    }
    if (lights || distantTraffic)
    {
        Hook("_ZN13CMovingThings4InitEv", MovingThingsInit, &MovingThingsInit_orig);
        Hook("_ZN13CMovingThings6RenderEv", MovingThingsRender, &MovingThingsRender_orig);
        Hook("_ZN13CMovingThings6UpdateEv", MovingThingsUpdate, &MovingThingsUpdate_orig);
    }
    // Neutral at ShadowDistance 1 and ViewDistance 0, so on whatever the settings: they can change while the game runs
    Hook("_ZN8CShadows17StoreStaticShadowEyhP9RwTextureP7CVectorffffshhhfffbf", StoreStaticShadowScaled, &StoreStaticShadow_orig);
    Hook("_ZN8CCoronas12DoSunAndMoonEv", DoSunAndMoon, &DoSunAndMoon_orig);
    if (detailDistance != 1.0f)
    {
        Hook("_ZN11CFileLoader10LoadObjectEPKc", LoadObject, &LoadObject_orig);
        Hook("_ZN11CFileLoader14LoadTimeObjectEPKc", LoadTimeObject, &LoadTimeObject_orig);
        Hook("_ZN7CEntity16SetupBigBuildingEv", SetupBigBuilding, &SetupBigBuilding_orig);
        LiftNormalObjectCap();
        if ((iplPool = sym<IplPool**>("_ZN9CIplStore8ms_pPoolE")))
        {
            Hook("_ZN9CIplStore15SetIplsRequiredERK7CVectori", SetIplsRequired, &SetIplsRequired_orig);
            Hook("_ZN9CIplStore8LoadIplsE7CVectorb", LoadIpls, &LoadIpls_orig);
        }
    }
    Hook("_ZN10CTimeCycle6UpdateEv", TimeCycleUpdate, &TimeCycleUpdate_orig);
}
static struct Startup { Startup() { Project2DFXInit(); } } startup;

// Live settings (Mod Loader's ml_android.h): called on the game's main thread when an .ini here is written.
// DistantLights (turned on), DistantTraffic, DistantCars and DetailDistance keep their value until the next start.
extern "C" __attribute__((visibility("default"))) int ML_ConfigChanged(const char* ini)
{
    const char* name = strrchr(ini, '/');
    if (strcasecmp(name ? name + 1 : ini, "SALodLights.ini") || !g_game) return 0;
    LoadConfig(ini);
    const bool restart = (lights && !atStart.lights) || distantTraffic != atStart.distantTraffic ||
                         distantCars != atStart.distantCars || detailDistance != atStart.detailDistance;
    lights = lights && atStart.lights;
    distantTraffic = atStart.distantTraffic; distantCars = atStart.distantCars; detailDistance = atStart.detailDistance;
    LOG("settings changed: lights %d (size %.2f, pools %d, searchlights %d), view +%.0f m, draw x%.2f, shadows x%.2f%s", lights,
        lightSize, pools, searchlights, viewDistance, drawDistance, shadowDistance, restart ? "; the rest at the next start" : "");
    return restart;
}
