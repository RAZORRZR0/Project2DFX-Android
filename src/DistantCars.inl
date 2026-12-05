// Distant traffic: cars and boats driving the game's path network beyond the game's own traffic, as 3D models with
// their lamps (or as one corona each with DistantTraffic = 1). Ported from PC Project2DFX: SALodLights/DistantCars.ixx
// and DistantCarRenderer.ixx; the simulation and the meshes (distant/) are PC Project2DFX's, unchanged.
// Included by main.cpp inside its anonymous namespace.

// ---- ThePaths (CPathFind), 64-bit layout of this build (see CPathFind::LoadPathFindData) ----
// CPathNode (40 bytes): next, prev pointers, then PC's 20 bytes at +0x10: position (int16 x, y, z in 1/8 m) +0x10,
// base link +0x18, link count etc. in the flags at +0x20. CCarPathLink is PC's 14 bytes, CNodeAddress 4,
// CCarPathLinkAddress 2 (link id 10 bits, area 6 bits).
namespace Paths
{
    constexpr int kMapAreas = 64;
    uint8_t* paths;                      // ThePaths
    template<class T> T* const* Array(size_t offset) { return (T* const*)(paths + offset); }
    uint8_t* Nodes(unsigned area) { return Array<uint8_t>(0x1008)[area]; }
    uint8_t* NaviNodes(unsigned area) { return Array<uint8_t>(0x1248)[area]; }
    uint32_t* NodeLinks(unsigned area) { return Array<uint32_t>(0x1488)[area]; }
    uint16_t* NaviLinks(unsigned area) { return Array<uint16_t>(0x1b48)[area]; }
    uint32_t Count(size_t offset, unsigned area) { return ((const uint32_t*)(paths + offset))[area]; }
    uint32_t NumVehicleNodes(unsigned area) { return Count(0x20e8, area); }
    uint32_t NumCarPathLinks(unsigned area) { return Count(0x2328, area); }
    uint32_t NumAddresses(unsigned area) { return Count(0x2448, area); }
    bool Loaded(unsigned area) { return area < kMapAreas && Nodes(area); }

    struct Node
    {
        const uint8_t* p;
        CVector Position() const { auto v = (const int16_t*)(p + 0x10); return { v[0] / 8.0f, v[1] / 8.0f, v[2] / 8.0f }; }
        int16_t BaseLink() const { return *(const int16_t*)(p + 0x18); }
        uint32_t Flags() const { return *(const uint32_t*)(p + 0x20); }
        unsigned Links() const { return Flags() & 0xF; }
        bool Disabled() const { return Flags() >> 5 & 1; }
        bool Water() const { return Flags() >> 7 & 1; }
        bool Highway() const { return Flags() >> 13 & 1; }
        unsigned Spawn() const { return Flags() >> 16 & 0xF; }
    };
    Node GetNode(unsigned area, unsigned index) { return { Nodes(area) + index * 40 }; }

    struct Link   // CCarPathLink
    {
        int16_t x, y; int16_t area, node; int8_t dirX, dirY, width; uint8_t lanes; uint16_t light;
    };
    static_assert(sizeof(Link) == 14);
}

void (*MakeRequestForNodesToBeLoaded)(void*, float, float, float, float);
float* carDensity;                       // CCarCtrl::CarDensityMultiplier
float* rain;                             // CWeather::Rain
void** vehiclePool;                      // CPools::ms_pVehiclePool
float (*FindGroundZ)(float, float, float, bool*, void**);
bool (*WaterLevelNoWaves)(float, float, float, float*, float*, float*);

constexpr float kCarScale = 1.2f;

struct TrafficGraph
{
    using Node = DistantTraffic::Node;
    using Edge = DistantTraffic::Edge;
    static unsigned Area(Node id) { return id >> 16; }
    static unsigned Index(Node id) { return id & 0xFFFF; }
    static bool NodeValid(Node id)
    {
        const unsigned area = Area(id), index = Index(id);
        return area < Paths::kMapAreas && Paths::Loaded(area) && index < Paths::NumVehicleNodes(area) &&
               !Paths::GetNode(area, index).Disabled() && Paths::GetNode(area, index).Position().z < 500.0f;
    }
    static bool Valid(const Edge& edge) { return NodeValid(edge.from) && NodeValid(edge.to); }
    static unsigned Degree(Node id) { return NodeValid(id) ? Paths::GetNode(Area(id), Index(id)).Links() : 0; }
    static Node RandomNode(uint32_t random)
    {
        unsigned total = 0;
        for (unsigned area = 0; area < Paths::kMapAreas; ++area)
            if (Paths::Loaded(area)) total += Paths::NumVehicleNodes(area);
        if (!total) return DistantTraffic::InvalidNode;
        unsigned offset = random % total;
        for (unsigned area = 0; area < Paths::kMapAreas; ++area)
        {
            if (!Paths::Loaded(area)) continue;
            const unsigned count = Paths::NumVehicleNodes(area);
            if (offset < count) return (area << 16) | offset;
            offset -= count;
        }
        return DistantTraffic::InvalidNode;
    }
    static size_t Outgoing(Node from, std::array<Edge, 16>& result)
    {
        if (!NodeValid(from)) return 0;
        const unsigned area = Area(from);
        const Paths::Node a = Paths::GetNode(area, Index(from));
        if (!Paths::NodeLinks(area) || !Paths::NaviLinks(area)) return 0;
        size_t count = 0;
        for (unsigned i = 0; i < a.Links() && count < result.size(); ++i)
        {
            const int connection = a.BaseLink() + i;
            if (connection < 0 || (unsigned)connection >= Paths::NumAddresses(area)) continue;
            const uint32_t address = Paths::NodeLinks(area)[connection];
            const int16_t toArea = (int16_t)(address & 0xFFFF), toNode = (int16_t)(address >> 16);
            const Node to = ((uint32_t)(uint16_t)toArea << 16) | (uint16_t)toNode;
            if (!NodeValid(to) || to == from) continue;
            const Paths::Node b = Paths::GetNode(Area(to), Index(to));
            if (a.Water() != b.Water()) continue;
            // The lane link of this connection (CPathFind::m_pNaviLinks, exterior areas only)
            const uint16_t navi = Paths::NaviLinks(area)[connection];
            const unsigned linkArea = navi >> 10, linkId = navi & 0x3FF;
            if (linkArea >= Paths::kMapAreas || linkId >= Paths::NumCarPathLinks(linkArea) || !Paths::NaviNodes(linkArea)) continue;
            const Paths::Link link = ((const Paths::Link*)Paths::NaviNodes(linkArea))[linkId];
            const unsigned leftLanes = link.lanes & 7, rightLanes = link.lanes >> 3 & 7;
            // PathFind::DoPathSearch(sameLaneOnly) uses the attached address to choose opposite/same-direction lanes
            const bool attached = link.area == toArea && link.node == toNode;
            const unsigned lanes = attached ? leftLanes : rightLanes;
            if (!lanes) continue;
            const CVector start = a.Position(), end = b.Position(), segment = end - start;
            const float length = segment.Magnitude2D();
            if (length < 1.0f) continue;
            const float px = link.x / 8.0f, py = link.y / 8.0f, dx = link.dirX / 100.0f, dy = link.dirY / 100.0f;
            const float sign = (dx * segment.x + dy * segment.y) >= 0 ? 1.0f : -1.0f;
            CVector direction(dx * sign, dy * sign, segment.z / length);
            direction.Normalise();
            const float t = std::clamp(((px - start.x) * segment.x + (py - start.y) * segment.y) / (length * length), 0.0f, 1.0f);
            Edge edge;
            edge.spawnRate = std::min(a.Spawn(), b.Spawn());
            edge.from = from;
            edge.to = to;
            edge.lanes = lanes;
            edge.position = { px, py, start.z + segment.z * t };
            edge.direction = direction;
            // SA's lane spacing is 5.4 m; the width byte is the road width, not a lane spacing
            edge.laneWidth = 5.4f;
            edge.laneOffset = (leftLanes == 0 || rightLanes == 0) ? (.5f - .5f * lanes) : .5f;
            edge.water = a.Water();
            // SA's direction bit has the opposite sense to III/VC
            if (!edge.water && attached == bool(link.lanes >> 6 & 1))
                edge.signal = link.light & 3;
            edge.speed = edge.water ? 8.0f : (a.Highway() ? 23.0f : 16.0f);
            result[count++] = edge;
        }
        return count;
    }
    static bool SpawnAllowed(const Edge&) { return true; }
    static void Hide(uint32_t) {}
};

// Per simulated car: the ground under it and its paint (DistantCarRenderer::State)
struct CarState
{
    bool sampled = false, grounded = false;
    uint32_t sampleTime = 0;
    CVector samplePosition, groundNormal{ 0, 0, 1 };
    float groundHeight = 0;
    bool appearanceSet = false;
    uint8_t paint = 0;
    float fade = 1.0f;
};

DistantTraffic::Simulation<TrafficGraph, CarState, true> traffic;
DistantTraffic::RealCars realCars;

// Coronas of the distant cars, drawn after the cars like the other distant lights
struct CarCorona { V3 pos; uint8_t r, g, b, a; float size; };
std::vector<CarCorona> carCoronas;
size_t lastDrawn;
void CarLight(const CVector& p, uint8_t r, uint8_t g, uint8_t b, uint8_t a, float size)
{
    carCoronas.push_back({ { p.x, p.y, p.z }, r, g, b, a, size });
}

bool StopForCars(unsigned group)
{
    const uint8_t phase = group == 1 ? LightForCars1() : LightForCars2();
    return phase == 1 || phase == 2;
}

void UpdateDistantTraffic()
{
    if (distantTraffic <= 0 || *currArea != 0 || !Paths::paths) return;
    const V3 c = Pos(camera);
    const CVector cam(c.x, c.y, c.z);
    const float farClip = Colour(0x50);
    MakeRequestForNodesToBeLoaded(Paths::paths, cam.x - farClip, cam.x + farClip, cam.y - farClip, cam.y + farClip);
    float density = std::clamp(*carDensity, 0.0f, 1.0f);
    if (*clockHours <= 5) density *= .65f;
    density *= 1.0f - .22f * *rain;
    density *= 1.0f - .16f * *foggyness;
    traffic.SetSignals(StopForCars(1), StopForCars(2));
    traffic.Update(std::clamp(*timeStep / 50.0f, 0.0f, 0.1f), (size_t)distantCars, density, cam, farClip);
    static int updates;
    if (++updates == 1500)
    {
        size_t active = 0;
        for (auto& car : traffic.cars) active += car.m_bActive;
        LOG("distant traffic: %zu of %zu cars driving, %zu drawn, %zu lamps", active, traffic.cars.size(), lastDrawn, carCoronas.size());
    }
}

// ---- the 3D cars (DistantCarRenderer::Frame on PC) ----
namespace CarRenderer
{
    struct Car { CVector base, direction; CarState* state; float fade, distance; bool boat; };
    std::vector<Car> cars;
    constexpr float kProbeDistance = 600.0f;
    float Saturate(float v) { return std::clamp(v, 0.0f, 1.0f); }

    // The ground under the car from the collision, while it is streamed in
    void Probe(Car& car, uint32_t now)
    {
        auto& state = *car.state;
        state.sampled = true;
        state.sampleTime = now;
        state.samplePosition = car.base;
        state.grounded = false;
        if (car.boat || car.distance > kProbeDistance * kProbeDistance) return;
        CVector forward = car.direction; forward.Normalise();
        CVector right(forward.y, -forward.x, 0); right.Normalise();
        const CVector offsets[] = { forward * (1.48f * kCarScale), forward * (-1.48f * kCarScale), right * (.8f * kCarScale),
                                    right * (-.8f * kCarScale) };
        float heights[4];
        for (int i = 0; i < 4; ++i)
        {
            const CVector p = car.base + offsets[i];
            bool found = false;
            // A little above the road, so a bridge over the path is not taken; never the ground far below
            heights[i] = FindGroundZ(p.x, p.y, p.z + 2.0f, &found, nullptr);
            if (!found || !std::isfinite(heights[i]) || std::abs(heights[i] - p.z) > 2.0f) return;
        }
        CVector f = offsets[0] - offsets[1]; f.z = heights[0] - heights[1];
        CVector r = offsets[2] - offsets[3]; r.z = heights[2] - heights[3];
        CVector normal = CrossProduct(r, f); normal.Normalise();
        if (normal.z < .7f) return;
        state.grounded = true;
        state.groundNormal = normal;
        state.groundHeight = (heights[0] + heights[1] + heights[2] + heights[3]) * .25f;
    }

    // The mesh fades into the camera's linear fog; its additive lamps must too
    float FogVisibility(const CVector& p)
    {
        auto cam = *(const uint8_t* const*)(scene + 8);
        if (!cam) return 1.0f;
        const float farPlane = *(const float*)(cam + 0xac), fogPlane = *(const float*)(cam + 0xb0);
        if (farPlane <= fogPlane) return 1.0f;
        // RwCamera (64-bit): viewMatrix at +0x40 (right, up, at, pos), frame buffer +0x80, far plane +0xac, fog +0xb0
        auto m = (const float*)(cam + 0x40);
        const float depth = p.x * m[2] + p.y * m[6] + p.z * m[10] + m[14];
        return Saturate((farPlane - depth) / (farPlane - fogPlane));
    }

    bool Add(const CVector& corona, const CVector& direction, CarState& state, float fade, bool boat, const CVector& camera,
             float screenW, float screenH)
    {
        fade = Saturate(fade * state.fade);
        if (fade <= .01f || direction.MagnitudeSqr() < .001f) return true;
        // The simulation raises its corona 0.55 m; the meshes stand on the road
        const CVector base = corona - CVector(0, 0, .55f);
        V3 center{ base.x, base.y, base.z + .8f * (boat ? 1.0f : kCarScale) }, screen;
        float w, h;
        if (!CalcScreenCoors(center, &screen, &w, &h, true, true)) return true;
        const float radius = boat ? 8.0f : 4.0f * kCarScale, mx = std::abs(w) * radius, my = std::abs(h) * radius;
        if (screen.x < -mx || screen.y < -my || screen.x > screenW + mx || screen.y > screenH + my) return true;
        cars.push_back({ base, direction, &state, fade, (base - camera).MagnitudeSqr(), boat });
        return true;
    }

    void Render(const CVector& camera)
    {
        lastDrawn = cars.size();
        if (cars.empty()) return;
        const uint32_t now = *timeMs;
        // At most 32 ground probes a frame, round robin
        static size_t cursor = 0;
        const size_t start = cursor % cars.size();
        int budget = 32;
        for (size_t n = 0; n < cars.size() && budget > 0; ++n)
        {
            const size_t i = (start + n) % cars.size();
            auto& car = cars[i];
            auto& state = *car.state;
            if (!state.sampled || now - state.sampleTime >= 350u || (car.base - state.samplePosition).MagnitudeSqr() > 36.0f)
            {
                Probe(car, now);
                --budget;
            }
            cursor = i + 1;
        }
        std::sort(cars.begin(), cars.end(), [](const Car& a, const Car& b) { return a.distance > b.distance; });
        static const DistantCarMesh::Mesh carMesh;
        static const DistantBoatMesh::Mesh boatMesh;
        static std::vector<Im3DVertex> vertices;
        static std::vector<uint16_t> indices;
        vertices.clear(); indices.clear();

        // Texture off, z test and write on, vertex alpha, normal blending, no culling (the wheels on the far side),
        // fog on; restored after
        const int states[8] = { 1, 6, 8, 12, 10, 11, 20, 14 };
        const uintptr_t values[8] = { 0, 1, 1, 1, 5, 6, 1, 1 };
        uint64_t saved[8] = {};
        for (int i = 0; i < 8; i++) { RwRenderStateGet(states[i], &saved[i]); RwRenderStateSet(states[i], (void*)values[i]); }
        auto flush = [&]
        {
            if (!vertices.empty() && Im3DTransform(vertices.data(), (uint32_t)vertices.size(), nullptr, 0x18))
            {
                Im3DRenderIndexed(3, indices.data(), (int)indices.size());
                Im3DEnd();
            }
            vertices.clear(); indices.clear();
        };

        const float hour = *clockHours + *clockMinutes / 60.0f;
        const float daylight = Saturate((hour - 5.5f) / 1.5f) * Saturate((20.5f - hour) / 2.0f);
        const float lamps = std::max(1.0f - daylight, *foggyness * .8f);
        static constexpr uint8_t paints[][3] = { { 175, 181, 180 }, { 53, 61, 66 }, { 134, 29, 25 }, { 30, 58, 99 },
            { 189, 178, 143 }, { 32, 70, 53 }, { 203, 202, 190 }, { 87, 82, 76 }, { 109, 118, 134 }, { 172, 139, 65 } };
        for (const auto& car : cars)
        {
            CVector position = car.base;
            const DistantCarMesh::Geometry& mesh = car.boat ? static_cast<const DistantCarMesh::Geometry&>(boatMesh) : carMesh;
            CVector forward = car.direction;
            if (car.boat)
            {
                forward.z = 0;
                float water;
                if (WaterLevelNoWaves(position.x, position.y, position.z, &water, nullptr, nullptr) && std::isfinite(water))
                    position.z = water;
            }
            forward.Normalise();
            CVector right(forward.y, -forward.x, 0); right.Normalise();
            CVector up = CrossProduct(right, forward); up.Normalise();
            const auto& ground = *car.state;
            // The cached ground plane, unless it is old or far: the path's own height and pitch otherwise
            if (!car.boat && ground.grounded && now - ground.sampleTime < 1000u && (car.base - ground.samplePosition).MagnitudeSqr() < 144.0f)
            {
                up = ground.groundNormal;
                const CVector delta = car.base - ground.samplePosition;
                const float height = ground.groundHeight - (up.x * delta.x + up.y * delta.y) / up.z;
                if (std::abs(height - car.base.z) < 2.0f)
                {
                    position.z = height;
                    forward = forward - up * DotProduct(forward, up); forward.Normalise();
                    right = CrossProduct(forward, up); right.Normalise();
                }
                else up = CrossProduct(right, forward);
            }
            const float scale = car.boat ? 1.0f : kCarScale;
            auto world = [&](const CVector& p) { return position + (right * p.x + forward * p.y + up * p.z) * scale; };
            auto normal = [&](const CVector& n) { return right * n.x + forward * n.y + up * n.z; };
            if (vertices.size() + mesh.vertices.size() > 16000) flush();
            const uint16_t base = (uint16_t)vertices.size();
            const float lightFade = car.fade * Saturate((car.fade - .10f) / .90f) * FogVisibility(position);
            const float lightSize = std::sqrt(lightFade);
            // One paint per car, kept while it drives
            if (!car.state->appearanceSet)
            {
                car.state->paint = (uint8_t)(rand() % std::size(paints));
                car.state->appearanceSet = true;
            }
            const auto& paint = paints[car.state->paint % std::size(paints)];
            const float ambient = .14f * (1.0f - daylight) + .14f * daylight + daylight * .42f;
            const float diffuse = daylight * .34f;
            const uint8_t alpha = (uint8_t)(255 * car.fade);
            for (const auto& v : mesh.vertices)
            {
                const CVector p = world(v.position), n = normal(v.normal);
                float light = ambient + diffuse * std::max(0.0f, DotProduct(n, CVector(-.35f, -.45f, .82f)));
                float r = paint[0], g = paint[1], b = paint[2];
                switch (v.material)
                {
                    case DistantCarMesh::BoatHull:
                        r = (float)(v.color >> 16 & 255); g = (float)(v.color >> 8 & 255); b = (float)(v.color & 255);
                        light = std::max(light, .30f);
                        break;
                    case DistantCarMesh::Glass: r = 44; g = 62; b = 73; break;
                    case DistantCarMesh::Rubber: r = 23; g = 24; b = 25; break;
                    case DistantCarMesh::Chrome: r = 135; g = 139; b = 140; break;
                    case DistantCarMesh::Headlight: r = 245; g = 239; b = 206; light = std::max(light, lamps); break;
                    case DistantCarMesh::Taillight: r = 175; g = 16; b = 10; light = std::max(light, lamps); break;
                    default: break;
                }
                vertices.push_back({ { p.x, p.y, p.z }, { n.x, n.y, n.z }, (uint8_t)std::min(255.0f, r * light),
                                     (uint8_t)std::min(255.0f, g * light), (uint8_t)std::min(255.0f, b * light), alpha, 0.0f, 0.0f });
            }
            for (short index : mesh.indices) indices.push_back(base + index);

            // Lamps, readable from the side too: dimmed by day, never through the body from above or behind
            CVector view = camera - position; view.Normalise();
            if (car.boat)
            {
                const float fwd = DotProduct(forward, view), side = DotProduct(right, view);
                const float sector = Saturate((fwd + .38f) / .15f);
                for (int lamp = 0; lamp < 3; ++lamp)
                {
                    const bool port = lamp == 0, starboard = lamp == 1;
                    const float strength = lamp == 2 ? 1.0f : sector * Saturate(.5f + (port ? -side : side) * 4.0f);
                    const auto a = (uint8_t)(220 * lightFade * strength * (.4f + .6f * lamps));
                    if (a >= 4)
                        CarLight(world({ port ? -1.6f : starboard ? 1.6f : 0.0f, lamp == 2 ? -3.0f : 2.0f, 1.4f }),
                                 starboard ? 30 : 255, port ? 25 : 240, lamp == 2 ? 220 : 20, a, .8f * lightSize);
                }
                continue;
            }
            const float facing = DotProduct(view, forward);
            const float vertical = Saturate((.95f - std::abs(DotProduct(view, up))) / .45f);
            const float glow = .55f + .45f * lamps;
            for (int lamp = 0; lamp < 4; ++lamp)
            {
                const bool front = lamp < 2;
                const float directional = Saturate(((front ? facing : -facing) + .45f) / .90f);
                const auto a = (uint8_t)(255 * lightFade * directional * vertical * glow);
                if (a >= 4)
                    CarLight(world({ (lamp % 2) ? .70f : -.70f, front ? 2.42f : -2.42f, .74f }), 255, front ? 246 : 28,
                             front ? 220 : 18, a, 1.6f * lightSize);
            }
        }
        flush();
        for (int i = 7; i >= 0; i--) RwRenderStateSet(states[i], (void*)saved[i]);
        cars.clear();
    }
}

// The distant traffic of this frame: models (or one corona) for the cars past the game's own traffic
void RenderDistantTraffic(float screenW, float screenH)
{
    carCoronas.clear();
    if (distantTraffic <= 0 || traffic.cars.empty() || *currArea != 0) return;
    const V3 c = Pos(camera);
    const CVector cam(c.x, c.y, c.z);
    const float maxDist = Colour(0x50);
    // The game's own cars: a distant one fades out where one of them drives (CVehicle is 0xc68 bytes in its pool)
    realCars.Gather(*vehiclePool, 0xc68, [](uint8_t* vehicle)
    {
        const V3 p = Pos(vehicle);
        return CVector(p.x, p.y, p.z);
    });
    const float nearScale = DistantTraffic::ViewDistanceScale(*fov);
    for (auto& car : traffic.cars)
    {
        if (!car.m_bActive) continue;
        const CVector pos = traffic.RenderPosition(car), dir = traffic.RenderDirection(car);
        const float distSqr = (pos - cam).MagnitudeSqr2D();
        // Seen from high above, nearby cars stay: they can't be driven into from up there
        const float high = std::clamp((cam.z - pos.z - 40.0f) / 60.0f, 0.0f, 1.0f);
        if (distSqr > maxDist * maxDist || (distSqr < 140.0f * 140.0f && high <= 0.0f)) continue;
        const float dist = std::sqrt(distSqr);
        if (dist < 0.001f) continue;
        float fade = std::clamp((maxDist - dist) / 250.0f, 0.0f, 1.0f) * std::max(high, std::clamp((dist * nearScale - 140.0f) / 120.0f, 0.0f, 1.0f));
        fade *= realCars.Fade(pos);
        if (distantTraffic >= 2)
        {
            CarRenderer::Add(pos, dir, car.m_visual, fade, car.m_bWaterNode, cam, screenW, screenH);
            continue;
        }
        // One corona: white headlights coming, red tail lights going; a boat's white masthead light
        const bool approaching = DotProduct(dir, cam - pos) > 0.0f;
        fade *= car.m_visual.fade;
        if (car.m_bWaterNode) CarLight(pos, 255, 242, 218, (uint8_t)(110 * fade), 2.6f);
        else CarLight(pos, 255, approaching ? 255 : 40, approaching ? 230 : 40, (uint8_t)(150 * fade), 4.0f);
    }
    CarRenderer::Render(cam);
}
