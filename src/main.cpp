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

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "Project2DFX", __VA_ARGS__)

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
    void (*RenderSprite)(float, float, float, float, float, uint8_t, uint8_t, uint8_t, int16_t, float, float, uint8_t);
    void (*RwRenderStateSet)(int, void*);
    void (*RwRenderStateGet)(int, void*);

    float& Colour(int offset) { return *(float*)(colours + offset); }
    bool ExteriorView() { return *currArea == 0 && *exitEnterState == 0 && *underWaterness == 0.0f; }

    // ---- settings (<plugin folder>/SALodLights.ini, written with the defaults when missing) ----
    bool lights = true;
    float lightSize = 1.0f, viewDistance = 500.0f, drawDistance = 1.5f, detailDistance = 1.5f;

    const char* kDefaultIni =
        "; Project2DFX for GTA San Andreas Android 2.11\n"
        "; Distant lights read SALodLights.dat next to this file.\n"
        "[LIGHTS]\n"
        "; Distant coronas of lamps, neons and traffic lights (0 = off)\n"
        "DistantLights = 1\n"
        "; Size of the distant coronas (0.25 to 4)\n"
        "DistantLightSize = 1.0\n"
        "[DISTANCE]\n"
        "; Metres added to the weather's far clip and fog outdoors (0 to 3000; the PC default is 1000)\n"
        "ViewDistance = 500\n"
        "; LOD models' draw distance multiplier outdoors (1 to 5; the PC default is 2.5)\n"
        "DrawDistance = 1.5\n"
        "; Multiplier of objects with an IDE draw distance of 300 m or less, interiors excepted (1 to 4; the PC\n"
        "; default is 2). Read when the game starts.\n"
        "DetailDistance = 1.5\n";

    // Mod Loader sets ML_PLUGIN_DIR only while it loads this plugin, and the path only works then (it is relative)
    std::string pluginDir;
    std::string PluginFile(const char* name) { return pluginDir.empty() ? std::string() : pluginDir + "/" + name; }

    void LoadConfig()
    {
        std::string path = PluginFile("SALodLights.ini");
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
        }
        fclose(f);
    }

    // ---- SALodLights.dat ----
    struct DatLight
    {
        V3 offset; uint8_t r, g, b, a; float size, drawDistance; int blink, noDistance;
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
            unsigned r, g, b, a; DatLight l{}; int searchlight;
            if (sscanf(p, "%u %u %u %u %f %f %f %f %f %d %d %d", &r, &g, &b, &a, &l.offset.x, &l.offset.y, &l.offset.z,
                       &l.size, &l.drawDistance, &l.blink, &l.noDistance, &searchlight) != 12 ||
                r > 255 || g > 255 || b > 255 || a > 255 || !std::isfinite(l.offset.x) || !std::isfinite(l.offset.y) ||
                !std::isfinite(l.offset.z) || !std::isfinite(l.size) || !std::isfinite(l.drawDistance))
                continue;
            l.r = r; l.g = g; l.b = b; l.a = a;
            datLights[model].push_back(l);
        }
        LOG("SALodLights.dat (%zu bytes): lights for %zu models", datText.size(), datLights.size());
    }

    // ---- lamps ----
    struct Lamp
    {
        V3 pos; uint8_t r, g, b, a; float size, gameRange; int blink, noDistance;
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
        Lamp l{ pos, d.r, d.g, d.b, d.a, d.size, drawDistance, d.blink, d.noDistance };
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
        const float c = cosf(e[3]), s = sinf(e[3]), modelDistance = DrawDistance(modelInfoPtrs[model]);
        auto [key, inserted] = entityKeys.try_emplace(Key(o), (int32_t)lastProcessed.size());
        if (!inserted) return;                  // already registered (a streamed IPL loaded again)
        lastProcessed.push_back(0);
        for (auto& d : it->second)
        {
            const V3& l = d.offset;
            V3 p = m ? V3{ o.x + m[0] * l.x + m[4] * l.y + m[8] * l.z, o.y + m[1] * l.x + m[5] * l.y + m[9] * l.z,
                           o.z + m[2] * l.x + m[6] * l.y + m[10] * l.z }
                     : V3{ o.x + l.x * c - l.y * s, o.y + l.x * s + l.y * c, o.z + l.z };
            AddLamp(p, d, std::min(d.drawDistance, modelDistance));
            lamps.back().entity = key->second;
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

    void (*MovingThingsInit_orig)();
    void MovingThingsInit()
    {
        MovingThingsInit_orig();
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

    void (*ProcessLights_orig)(void*);
    void ProcessLights(void* entity)
    {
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

    void ScaleDetail(const char* line)
    {
        int id;
        if (detailDistance == 1.0f || sscanf(line, "%d", &id) != 1 || id < 0 || (size_t)id >= modelInfoCount) return;
        // Kept at 300 m or less: past it the game takes an instance for a big building (a LOD), and it crashes
        // (CStreaming::DeleteAllRwObjects) when that instance is a dummy or an object. PC Project2DFX patches those
        // checks (ObjectDistance.hpp); here the extra range stops at the cap.
        if (void* mi = modelInfoPtrs[id]; mi && !InteriorModel(id) && DrawDistance(mi) <= 300.0f)
            DrawDistance(mi) = std::min(300.0f, DrawDistance(mi) * detailDistance);
    }
    void* (*LoadObject_orig)(const char*);
    void* LoadObject(const char* line) { void* r = LoadObject_orig(line); ScaleDetail(line); return r; }
    void* (*LoadTimeObject_orig)(const char*);
    void* LoadTimeObject(const char* line) { void* r = LoadTimeObject_orig(line); ScaleDetail(line); return r; }

    // View and draw distance: added to the timecycle's values after the game works them out, taken off again before
    struct { float far, fog, lod; bool set; } applied;
    float currentView;
    void (*TimeCycleUpdate_orig)();
    void TimeCycleUpdate()
    {
        if (applied.set)
        {
            if (Colour(0x50) == applied.far) Colour(0x50) -= currentView;
            if (Colour(0x54) == applied.fog) Colour(0x54) -= currentView;
            if (Colour(0xa8) == applied.lod) Colour(0xa8) /= drawDistance;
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
        applied = { Colour(0x50), Colour(0x54), Colour(0xa8), true };
    }

    // ---- distant light rendering (CLODLights::RegisterLODLights and RenderBuffered on PC, as one pass) ----
    float Pulse(uint32_t time, uint32_t on, uint32_t off)
    {
        uint32_t phase = time % (on + off);
        if (phase >= on) return 0.0f;
        float fade = std::clamp(std::min((float)phase, (float)(on - phase)) / std::min(500.0f, on * .5f), 0.0f, 1.0f);
        return fade * fade * (3.0f - 2.0f * fade);
    }

    void RenderLights()
    {
        ++frame;
        std::lock_guard<std::mutex> lock(lampsMutex);
        if (!lights || lamps.empty() || *currArea != 0 || !coronaTexture[0]) return;

        const int hours = *clockHours, minutes = *clockMinutes, nTime = hours * 60 + minutes;
        const bool night = hours >= 20 || hours < 7;
        // Distant look: on from 20:00, full 21:00 to 03:00, off at 07:00
        const float nightAlpha = !night ? 0.0f : nTime >= 20 * 60 ? std::clamp((15.0f / 16.0f) * nTime - 1095.0f, 0.0f, 255.0f) / 255.0f
                               : nTime < 3 * 60 ? 1.0f : std::clamp((-15.0f / 16.0f) * nTime + 424.0f, 0.0f, 255.0f) / 255.0f;
        // The game's lamps follow the day/night balance
        const float m = (float)nTime;
        const float lampFade = m < 360 ? 1.0f : m < 420 ? (420 - m) / 60 : m < 1200 ? 0.0f : m >= 1260 ? 1.0f : 1.0f - (1260 - m) / 60;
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

            const float range = traffic ? 550.0f : lamp.gameRange;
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
                float blinking = 1.0f;
                if (lamp.blink == 1) blinking = Pulse(time, 500, 500);
                else if (lamp.blink >= 2 && lamp.blink <= 7)
                {
                    uint32_t on = (lamp.blink - 1) * 1000, off = lamp.blink == 7 ? 4000 : on;
                    blinking = Pulse(time, on, off);
                }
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
        for (int i = 0; i < 5; i++) RwRenderStateSet(states[i], (void*)saved[i]);
    }

    void (*MovingThingsRender_orig)();
    void MovingThingsRender() { MovingThingsRender_orig(); RenderLights(); }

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

    template<class F> bool Hook(const char* name, F* repl, F** orig)
    {
        if (shadowhook_hook_sym_name(kGame, name, (void*)repl, (void**)orig)) return true;
        LOG("%s hook failed: %s", name, shadowhook_to_errmsg(shadowhook_get_errno()));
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
    RenderSprite = sym<decltype(RenderSprite)>("_ZN7CSprite32RenderOneXLUSprite_Rotate_AspectEfffffhhhsffh");
    RwRenderStateSet = sym<decltype(RwRenderStateSet)>("_Z16RwRenderStateSet13RwRenderStatePv");
    RwRenderStateGet = sym<decltype(RwRenderStateGet)>("_Z16RwRenderStateGet13RwRenderStatePv");

    void* needed[] = { modelInfoPtrs, colours, clockHours, clockMinutes, timeMs, timeStep, fov, foggyness, underWaterness,
                       currArea, exitEnterState, camera, scene, coronaTexture, (void*)GetModelInfo, (void*)FindTrafficLightType,
                       (void*)LightForCars1, (void*)LightForCars2, (void*)CalcScreenCoors, (void*)RenderSprite, (void*)RwRenderStateSet, (void*)RwRenderStateGet };
    for (void* p : needed)
        if (!p) { LOG("a game symbol is missing; doing nothing"); return; }

    if (const char* dir = getenv("ML_PLUGIN_DIR")) pluginDir = dir;
    LoadConfig();
    if (lights) ReadDat();
    LOG("lights %d (size %.2f), view +%.0f m, draw x%.2f, detail x%.2f", lights, lightSize, viewDistance, drawDistance, detailDistance);

    if (lights)
    {
        Hook("_ZN11CFileLoader9LoadLevelEPKc", LoadLevel, &LoadLevel_orig);
        Hook("_ZN11CFileLoader18LoadObjectInstanceEP19CFileObjectInstancePKc", LoadObjectInstance, &LoadObjectInstance_orig);
        Hook("_ZN13CMovingThings4InitEv", MovingThingsInit, &MovingThingsInit_orig);
        Hook("_ZN13CMovingThings6RenderEv", MovingThingsRender, &MovingThingsRender_orig);
        Hook("_ZN7CEntity22ProcessLightsForEntityEv", ProcessLights, &ProcessLights_orig);
    }
    if (detailDistance != 1.0f)
    {
        Hook("_ZN11CFileLoader10LoadObjectEPKc", LoadObject, &LoadObject_orig);
        Hook("_ZN11CFileLoader14LoadTimeObjectEPKc", LoadTimeObject, &LoadTimeObject_orig);
    }
    if (viewDistance > 0.0f || drawDistance != 1.0f)
        Hook("_ZN10CTimeCycle6UpdateEv", TimeCycleUpdate, &TimeCycleUpdate_orig);
}
static struct Startup { Startup() { Project2DFXInit(); } } startup;
