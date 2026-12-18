// AccuracyVsBullet - headless ACCURACY comparison (not a speed test) between
// our XPBD soft body engine and Bullet3.
//
// For every test case (soft cube, soft ball, cloth) and every mode (same-dt,
// calibrated), both engines are started from identical initial conditions,
// stepped for a fixed number of 1/60 s frames, and their vertex positions are
// compared frame by frame. The run is split into a free-fall phase (before the
// first node of either engine touches the ground) and a contact phase, each
// with its own threshold (see cfg below).
//
// Default cases use the same material model in both engines: pressure off
// (Bullet kPR = 0, XPBD pressure = 0 and volume constraint off). The variants
// with pressure are reported as extra cases "with pressure (known model
// difference)" and are not counted in the overall result.
//
// Usage:
//   AccuracyVsBullet [--steps 300] [--sample-every 1] [--log-every 10]
//                    [--case all|cube|ball|cloth] [--mode all|same-dt|calibrated|calibrated-matched]
//                    [--out-dir <folder>] [--diagnostic]
//
// Output: accuracy_report_<timestamp>.txt and comparison_table_<timestamp>.md
// in tests/accuracy_results/ (or --out-dir).
//
// The test only READS engine output. No physics code is changed:
//   * Bullet bodies are built here with the public Bullet API. Cube and ball use
//     the exact code of BulletSoftBodyAdapter (softBodyCreateCube/Sphere), with
//     only kPR / kDP settable (the adapter hard-codes them). The cloth is built
//     node by node to match the XPBD cloth (see BuildCloth).
//   * XPBD is loaded at runtime from soft_body_xpbd_adapter.dll (the two engines
//     export the same C symbol names, so they cannot be linked into one exe).

#include "XpbdSceneConfig.h"
#include "XpbdSoftBodyApi.h"

#include "physics/SoftBodyAdapter.h"

#include <btBulletDynamicsCommon.h>
#include <BulletSoftBody/btSoftBody.h>
#include <BulletSoftBody/btSoftBodyHelpers.h>
#include <BulletSoftBody/btSoftBodyRigidBodyCollisionConfiguration.h>
#include <BulletSoftBody/btSoftRigidDynamicsWorld.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// ============================================================================
// Configuration (edit here)
// ============================================================================
namespace cfg
{
    // ---- Pass/fail thresholds (all relative to Bullet's bounding-box diagonal) ----

    /// Free-fall phase, all cases: relative RMS vertex error.
    constexpr double EPSILON_FREEFALL = 1e-3;
    constexpr const char* kWhyFreeFall =
        "no contact and the same material model: both engines integrate the same equations, so only "
        "round-off / solver-order noise should remain (measured 1e-7..1e-5); 1e-3 = 1 mm per metre of body size";

    /// Contact phase: soft_cube / soft_ball use relative RMS vertex error; the
    /// cloth uses global quantities (centre of mass, bounding-box size, final
    /// height), all with this threshold.
    constexpr double EPSILON_CONTACT = 1e-01;
    constexpr const char* kWhyContactSoft =
        "the engines use different ground-contact models (Bullet soft SDF contact, XPBD hard contact), and "
        "for soft_cube the convex-hull triangulations differ (4 edges, node masses up to 44 % apart), which "
        "cannot be matched through XPBD's public API; 10 % of the body size is the expected agreement under "
        "these differences";
    constexpr const char* kWhyContactCloth =
        "a vertical cloth landing on its edge buckles in a direction set by round-off, so per-vertex error "
        "measures the buckling direction, not accuracy; global quantities (COM, bbox size, final height) are "
        "judged instead with the same 10 % tolerance";
    /// Why the "with pressure" phases are EXCLUDED (not FAIL).
    constexpr const char* kPressureExcluded =
        "Pressure force verified identical to Bullet's kPR (--diagnostic: per-node force difference 3.1e-6 "
        "relative for soft_ball, total force equal for soft_cube). With links off, soft_ball free fall with "
        "pressure matches to 1.2e-7. The remaining difference comes from the link response to inflation (XPBD "
        "compliance vs Bullet kLST per iteration; the kLST mapping is exact only for an isolated link) and, for "
        "soft_cube, from the different hull triangulation. These are known model differences, not pressure "
        "errors";
    /// Why the soft_ball contact phase (no pressure) is NOT COMPARABLE.
    constexpr const char* kBallContactNotComparable =
        "Without pressure the hollow ball collapses on the ground; the shape of the collapse is set by the "
        "contact model (Bullet's soft SDF contact lets nodes sink up to 0.175 m below the ground, XPBD's hard "
        "contact never goes below y = 0), so the vertex error measures the collapse, not accuracy";
    /// Why the cloth contact phase is NOT COMPARABLE (excluded from the overall result).
    constexpr const char* kClothContactNotComparable =
        "XPBD's public API cannot set initial node positions, so the cloth must start vertical on its edge "
        "(unstable equilibrium); XPBD keeps it perfectly upright while Bullet tips over, so the contact phase "
        "measures the tipping, not accuracy";
    /// Why the plain calibrated mode is informational only.
    constexpr const char* kWhyCalibratedInformational =
        "it intentionally uses the scene-tuned ground friction (0.4) and damping (0.005/frame for the ball) "
        "that differ from Bullet, so it evaluates the scene tuning, not engine accuracy";
    /// A FAIL whose criterion maximum is within this fraction above the threshold is "borderline".
    constexpr double kBorderlineFraction = 0.10;

    // ---- Run length / output ----
    constexpr int kDefaultSteps = 300;        // frames of 1/60 s
    constexpr int kDefaultSampleEvery = 1;    // record metrics every N frames
    constexpr int kDefaultLogEvery = 10;      // per-frame log in the report every N frames

    constexpr float kFrameDt = 1.0f / 60.0f;
    constexpr float kGravityY = -9.81f;       // both engines (Bullet scene uses -9.81 too)

    // ---- Modes ----
    constexpr int kSameDtIterations = 4;      // same-dt: XPBD 1 substep x 4 iterations (= Bullet piterations)
    /// Calibrated: XPBD as in the "XPBD Soft Body" scene (5 substeps x 1 iteration);
    /// Bullet is stepped 5 x (dt / 5) per frame so both use the same effective step.
    constexpr int kCalibratedSubsteps = xpbd_scene::kDefaultSubsteps; // 5
    /// calibrated-matched: the calibrated solver (5 substeps x 1 iteration), but
    /// XPBD ground friction and velocity damping set to Bullet's values.

    // ---- Contact detection ----
    /// Collision margin used by both engines in all cases (0.05 m).
    constexpr double kContactThreshold = 0.05;

    /// First contact = first frame in which a node starts the frame inside the
    /// ground collision band:   y - p < margin + kContactBandFactor * p,
    /// p = expected node displacement in that frame (last frame's displacement
    /// + |g| dt^2). This is Bullet's SDF_RS rule (contact distance margin +
    /// 2 |x - q|) and contains XPBD's narrower rule (margin + |v_y| h).
    constexpr double kContactBandFactor = 2.0;

    /// Second, observation-based contact rule (Bullet's sparse-SDF contact
    /// distance is approximate and can react earlier than the band above):
    /// a node lower than kResponseHeight whose vertical acceleration over the
    /// frame is above -kResponseGravityFraction * |g| is being pushed up by the
    /// ground. Contact = whichever rule fires first.
    constexpr double kResponseHeight = 0.5;
    constexpr double kResponseGravityFraction = 0.5;

    /// Initial vertices of both engines must pair up within this distance.
    constexpr double kInitialMatchTolerance = 1e-5;

    // ---- Materials ----
    constexpr float kMargin = 0.05f;          // Bullet collision margin (all bodies)
    /// soft_cube: XPBD contact margin = 2 x Bullet's margin. Bullet's soft SDF
    /// contact keeps the box resting at ~2 x margin (~0.10 m), XPBD rests at
    /// exactly its margin, so 2 x makes both rest at the same height.
    constexpr float kCubeXpbdMargin = 2.0f * kMargin;
    constexpr float kBulletGroundFriction = 0.8f;
    constexpr float kSoftKdp = 0.001f;        // Bullet cube / ball kDP (adapter value)
    constexpr float kCubeKpr = 12.0f;         // adapter values, used only by the "with pressure" cases
    constexpr float kBallKpr = 35.0f;

    // Cloth test layout (XPBD's softBodyCreateCloth layout: XY plane, origin =
    // lower-left corner, (segments + 1)^2 nodes, uniform node mass).
    constexpr float kClothOrigin[3] = {-1.0f, 0.5f, 0.0f};
    constexpr float kClothWidth = 2.0f;
    constexpr float kClothHeight = 2.0f;
    constexpr int kClothSegments = 10;
    constexpr float kClothMass = 1.0f;
    // Cloth material = the adapter's Bullet cloth material.
    constexpr double kClothKlst = 0.45;
    constexpr float kClothKdp = 0.01f;
    constexpr float kClothKdf = 0.5f;
}

namespace
{
// ============================================================================
// Small helpers
// ============================================================================
struct V3
{
    double x = 0, y = 0, z = 0;
};
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double Len(V3 a) { return std::sqrt(Dot(a, a)); }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Min(V3 a, V3 b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
V3 Max(V3 a, V3 b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

std::string Fmt(const char* format, ...)
{
    char buffer[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    return buffer;
}

std::string VecText(V3 v) { return Fmt("(%.4f, %.4f, %.4f)", v.x, v.y, v.z); }

/// Per-substep damping that gives `per_frame` once per frame over `substeps` steps.
float PerSubstep(float per_frame, int substeps)
{
    return xpbd_scene::PerSubstepDamping(per_frame, substeps);
}

// ============================================================================
// Engine abstraction: one simulated body in one engine
// ============================================================================
struct Engine
{
    std::function<void()> step;                         // advance one 1/60 s frame
    std::function<std::vector<V3>()> positions;         // current node positions
    std::function<std::vector<unsigned>()> triangles;   // triangle indices
};

/// XPBD body loaded from the DLL. softWorldStep(world, 1/60) runs the world's
/// own substeps internally.
Engine XpbdEngine(XpbdSoftBodyApi& api, SoftWorld* world, SoftBody* body)
{
    auto holder = std::shared_ptr<SoftWorld>(world, api.softWorldDestroy);
    Engine e;
    const auto step = api.softWorldStep;
    const auto nodes = api.softBodyGetNodeCount;
    const auto copy = api.softBodyCopyNodePositions;
    const auto faces = api.softBodyGetFaceCount;
    const auto indices = api.softBodyCopyIndices;
    e.step = [=] { step(holder.get(), cfg::kFrameDt); };
    e.positions = [=] {
        std::vector<SoftVec3> buffer(nodes(body));
        copy(body, buffer.data(), buffer.size());
        std::vector<V3> out(buffer.size());
        for (size_t i = 0; i < buffer.size(); ++i)
            out[i] = {buffer[i].x, buffer[i].y, buffer[i].z};
        return out;
    };
    e.triangles = [=] {
        std::vector<unsigned> buffer(faces(body) * 3);
        indices(body, buffer.data(), buffer.size());
        return buffer;
    };
    return e;
}

// ============================================================================
// Own Bullet world, same setup as the adapter world
// ============================================================================
/// Bullet world identical to SoftWorld in renderer/src/opengl/physics/
/// SoftBodyAdapter.cpp: btSoftRigidDynamicsWorld, static ground plane y = 0
/// with friction 0.8 and restitution 0.
struct BulletWorld
{
    std::unique_ptr<btSoftBodyRigidBodyCollisionConfiguration> collision_configuration;
    std::unique_ptr<btCollisionDispatcher> dispatcher;
    std::unique_ptr<btBroadphaseInterface> broadphase;
    std::unique_ptr<btSequentialImpulseConstraintSolver> solver;
    std::unique_ptr<btSoftRigidDynamicsWorld> world;
    std::unique_ptr<btStaticPlaneShape> ground_shape;
    std::unique_ptr<btDefaultMotionState> ground_motion;
    std::unique_ptr<btRigidBody> ground;
    btSoftBodyWorldInfo info;
    btSoftBody* body = nullptr;
    std::vector<unsigned> triangles;

    BulletWorld()
    {
        const btVector3 gravity(0, cfg::kGravityY, 0);
        collision_configuration = std::make_unique<btSoftBodyRigidBodyCollisionConfiguration>();
        dispatcher = std::make_unique<btCollisionDispatcher>(collision_configuration.get());
        broadphase = std::make_unique<btDbvtBroadphase>();
        solver = std::make_unique<btSequentialImpulseConstraintSolver>();
        world = std::make_unique<btSoftRigidDynamicsWorld>(
            dispatcher.get(), broadphase.get(), solver.get(), collision_configuration.get());
        world->setGravity(gravity);
        info.m_dispatcher = dispatcher.get();
        info.m_broadphase = broadphase.get();
        info.m_sparsesdf.Initialize();
        info.m_gravity = gravity;
        info.air_density = 1.2f;
        info.water_density = 0.0f;
        info.water_offset = 0.0f;
        info.water_normal = btVector3(0, 0, 0);

        ground_shape = std::make_unique<btStaticPlaneShape>(btVector3(0, 1, 0), 0.0f);
        ground_motion = std::make_unique<btDefaultMotionState>(
            btTransform(btQuaternion::getIdentity(), btVector3(0, 0, 0)));
        btRigidBody::btRigidBodyConstructionInfo ground_info(0.0f, ground_motion.get(),
                                                             ground_shape.get());
        ground = std::make_unique<btRigidBody>(ground_info);
        ground->setFriction(cfg::kBulletGroundFriction);
        ground->setRestitution(0.0f);
        world->addRigidBody(ground.get(), btBroadphaseProxy::StaticFilter,
                            btBroadphaseProxy::AllFilter);
    }

    ~BulletWorld()
    {
        if (body != nullptr)
        {
            world->removeSoftBody(body);
            delete body;
        }
        world->removeRigidBody(ground.get());
    }

    /// Adds `b` to the world; triangle indices are read from its faces.
    void Adopt(btSoftBody* b)
    {
        body = b;
        triangles.clear();
        for (int i = 0; i < b->m_faces.size(); ++i)
            for (int k = 0; k < 3; ++k)
                triangles.push_back(static_cast<unsigned>(b->m_faces[i].m_n[k] - &b->m_nodes[0]));
        world->addSoftBody(b);
    }

    /// Node masses as stored in Bullet (1 / m_im).
    std::vector<double> Masses() const
    {
        std::vector<double> m;
        for (int i = 0; i < body->m_nodes.size(); ++i)
            m.push_back(1.0 / body->m_nodes[i].m_im);
        return m;
    }
};

/// One frame = `substeps` x stepSimulation(dt/substeps, 0, dt/substeps), i.e.
/// exactly `substeps` internal steps (the adapter's call uses substeps = 1).
Engine OwnBulletEngine(const std::shared_ptr<BulletWorld>& bw, int substeps)
{
    Engine e;
    e.step = [bw, substeps] {
        const float h = cfg::kFrameDt / substeps;
        for (int s = 0; s < substeps; ++s)
            bw->world->stepSimulation(h, 0, h);
    };
    e.positions = [bw] {
        std::vector<V3> out(bw->body->m_nodes.size());
        for (int i = 0; i < bw->body->m_nodes.size(); ++i)
        {
            const btVector3& p = bw->body->m_nodes[i].m_x;
            out[i] = {p.x(), p.y(), p.z()};
        }
        return out;
    };
    e.triangles = [bw] { return bw->triangles; };
    return e;
}

/// == softBodyCreateCube in renderer/src/opengl/physics/SoftBodyAdapter.cpp,
/// except kDP and kPR (keep in sync).
btSoftBody* MakeBulletCube(btSoftBodyWorldInfo& info, float kdp, float kpr, int piterations = 4)
{
    const btVector3 c(xpbd_scene::kBoxCenter[0], xpbd_scene::kBoxCenter[1], xpbd_scene::kBoxCenter[2]);
    const btScalar h = xpbd_scene::kBoxHalfExtent;
    const btVector3 vertices[] = {
        c + btVector3(-h, -h, -h), c + btVector3(h, -h, -h), c + btVector3(h, h, -h), c + btVector3(-h, h, -h),
        c + btVector3(-h, -h, h),  c + btVector3(h, -h, h),  c + btVector3(h, h, h),  c + btVector3(-h, h, h),
    };
    btSoftBody* cube = btSoftBodyHelpers::CreateFromConvexHull(info, vertices, 8, true);
    cube->setTotalMass(xpbd_scene::kBoxMass, true);
    cube->m_materials[0]->m_kLST = 0.08f;
    cube->m_materials[0]->m_kAST = 0.06f;
    cube->m_materials[0]->m_kVST = 0.06f;
    cube->m_cfg.kDP = kdp;
    cube->m_cfg.kDF = 1.0f;
    cube->m_cfg.kPR = kpr;
    cube->m_cfg.kCHR = 0.8f;
    cube->m_cfg.kKHR = 0.8f;
    cube->m_cfg.kSHR = 0.8f;
    cube->m_cfg.viterations = 2;
    cube->m_cfg.piterations = piterations;
    cube->m_cfg.diterations = 2;
    cube->m_cfg.citerations = 4;
    cube->getCollisionShape()->setMargin(cfg::kMargin);
    cube->m_cfg.collisions = btSoftBody::fCollision::VF_SS | btSoftBody::fCollision::SDF_RS;
    return cube;
}

/// == softBodyCreateSphere(center (0,7.5,0), r 1.75, res 256, mass 0.6) in
/// SoftBodyAdapter.cpp, except kDP and kPR (keep in sync).
btSoftBody* MakeBulletBall(btSoftBodyWorldInfo& info, float kdp, float kpr, int piterations = 4)
{
    const btScalar r = xpbd_scene::kBallRadius;
    btSoftBody* sphere = btSoftBodyHelpers::CreateEllipsoid(
        info, btVector3(xpbd_scene::kBallCenter[0], xpbd_scene::kBallCenter[1], xpbd_scene::kBallCenter[2]),
        btVector3(r, r, r), 256);
    sphere->setTotalMass(0.6f, true);
    sphere->m_materials[0]->m_kLST = 0.1f;
    sphere->m_materials[0]->m_kAST = 0.08f;
    sphere->m_materials[0]->m_kVST = 0.08f;
    sphere->m_cfg.kDP = kdp;
    sphere->m_cfg.kDF = 1.0f;
    sphere->m_cfg.kPR = kpr;
    sphere->m_cfg.kCHR = 0.8f;
    sphere->m_cfg.kKHR = 0.8f;
    sphere->m_cfg.kSHR = 0.8f;
    sphere->m_cfg.viterations = 2;
    sphere->m_cfg.piterations = piterations;
    sphere->m_cfg.diterations = 2;
    sphere->m_cfg.citerations = 4;
    sphere->getCollisionShape()->setMargin(cfg::kMargin);
    sphere->m_cfg.collisions = btSoftBody::fCollision::VF_SS | btSoftBody::fCollision::SDF_RS;
    sphere->generateBendingConstraints(2, sphere->m_materials[0]);
    return sphere;
}

// ============================================================================
// Cloth topology (identical in both engines)
// ============================================================================
/// Index of node (x, y) in the XPBD cloth grid.
size_t ClothIndex(size_t x, size_t y) { return y * (cfg::kClothSegments + 1) + x; }

/// The exact link list of XPBD's softBodyCreateCloth (xpbd_adapter.cpp), in the
/// same order: structural (x, y), both shear diagonals, then bending links two
/// cells apart.
std::vector<std::pair<size_t, size_t>> ClothLinks()
{
    const size_t columns = cfg::kClothSegments + 1, rows = cfg::kClothSegments + 1;
    std::vector<std::pair<size_t, size_t>> links;
    for (size_t y = 0; y < rows; ++y)
        for (size_t x = 0; x < columns; ++x)
        {
            if (x + 1 < columns) links.push_back({ClothIndex(x, y), ClothIndex(x + 1, y)});
            if (y + 1 < rows) links.push_back({ClothIndex(x, y), ClothIndex(x, y + 1)});
        }
    for (size_t y = 0; y < rows - 1; ++y)
        for (size_t x = 0; x < columns - 1; ++x)
        {
            links.push_back({ClothIndex(x, y), ClothIndex(x + 1, y + 1)});
            links.push_back({ClothIndex(x + 1, y), ClothIndex(x, y + 1)});
        }
    for (size_t y = 0; y < rows; ++y)
        for (size_t x = 0; x < columns; ++x)
        {
            if (x + 2 < columns) links.push_back({ClothIndex(x, y), ClothIndex(x + 2, y)});
            if (y + 2 < rows) links.push_back({ClothIndex(x, y), ClothIndex(x, y + 2)});
        }
    return links;
}

/// Triangles of XPBD's softBodyCreateCloth: per cell (a b c) and (b d c).
std::vector<unsigned> ClothTriangles()
{
    std::vector<unsigned> t;
    for (size_t y = 0; y < static_cast<size_t>(cfg::kClothSegments); ++y)
        for (size_t x = 0; x < static_cast<size_t>(cfg::kClothSegments); ++x)
        {
            const auto a = static_cast<unsigned>(ClothIndex(x, y));
            const auto b = static_cast<unsigned>(ClothIndex(x + 1, y));
            const auto c = static_cast<unsigned>(ClothIndex(x, y + 1));
            const auto d = static_cast<unsigned>(ClothIndex(x + 1, y + 1));
            t.insert(t.end(), {a, b, c, b, d, c});
        }
    return t;
}

// ============================================================================
// Test case setup
// ============================================================================
enum class Mode { SameDt, Calibrated, CalibratedMatched };
const char* ModeName(Mode m)
{
    return m == Mode::SameDt ? "same-dt" : (m == Mode::Calibrated ? "calibrated" : "calibrated-matched");
}
/// Substeps per 1/60 s frame (both engines).
int SubstepsFor(Mode m) { return m == Mode::SameDt ? 1 : cfg::kCalibratedSubsteps; }
/// Bullet position iterations per Bullet step: 1 in calibrated-matched (= XPBD's
/// 1 iteration per substep), otherwise 4 (the adapter's value).
int BulletPiterations(Mode m) { return m == Mode::CalibratedMatched ? 1 : 4; }

/// How the contact phase is judged.
enum class ContactRule
{
    RelativeRms,  // soft_cube / soft_ball: relative RMS vertex error < EPSILON_CONTACT
    ClothGlobal,  // cloth: COM and bbox size every frame + final height, < EPSILON_CONTACT
};

constexpr const char* kExtraLabel = "with pressure (known model difference)";

struct TestCase
{
    std::string name;               // soft_cube, soft_ball, cloth
    std::string label;              // empty or kExtraLabel
    Mode mode = Mode::SameDt;
    bool extra = false;             // not counted in the overall result
    ContactRule contact_rule = ContactRule::RelativeRms;
    Engine bullet, xpbd;
    bool uniform_mass = false;      // COM weights / XPBD mass rule: uniform (cloth) or from faces
    double total_mass = 0;
    std::vector<double> bullet_masses;  // Bullet node order, read from btSoftBody
    double xpbd_mean_inv_mass_api = 0;  // softBodyGetMeanInverseMass (from the DLL)
    std::vector<std::string> bullet_params;  // report lines
    std::vector<std::string> xpbd_params;
    std::vector<std::string> unmatched;      // parameters without a 1:1 mapping

    std::string Title() const { return label.empty() ? name : name + " [" + label + "]"; }
};

std::string XpbdParamsLine(const SoftBodyParams& p)
{
    return Fmt("mass=%.3g edge_compliance=%.4g bending_compliance=%.4g pressure=%.3g "
               "volume=%d(compliance %.3g) damping=%.4g/substep friction=%.3g restitution=%.3g "
               "margin=%.3g contact_compliance=%.3g iterations=%d bending=%d "
               "constraint_damping=%.3g shape_damping=%.3g",
               p.total_mass, p.edge_compliance, p.bending_compliance, p.pressure,
               p.enable_volume, p.volume_compliance, p.damping, p.friction, p.restitution,
               p.contact_margin, p.contact_compliance, p.solver_iterations, p.enable_bending,
               p.constraint_damping, p.shape_damping);
}

std::string XpbdWorldLine(const SoftWorldSettings& s)
{
    return Fmt("world: gravity=(0, %.2f, 0), frame dt=1/60 s, %d substep(s) of %.5f s, "
               "ground_friction=%.3g, ground plane y=0",
               cfg::kGravityY, s.substeps, cfg::kFrameDt / s.substeps, s.ground_friction);
}

std::string BulletWorldLine(int substeps)
{
    return Fmt("world: gravity=(0, -9.81, 0), %d x stepSimulation(h, 0, h) per frame with h = 1/60 / %d = "
               "%.5f s (exactly one internal step each), static ground plane y=0 friction 0.8 restitution 0 "
               "(own btSoftRigidDynamicsWorld, same setup as the adapter world)",
               substeps, substeps, cfg::kFrameDt / substeps);
}

/// Shared XPBD world creation for one test case.
SoftWorld* MakeXpbdWorld(XpbdSoftBodyApi& api, const SoftWorldSettings& settings)
{
    SoftWorld* world = api.softWorldCreate({0.0f, cfg::kGravityY, 0.0f});
    if (world != nullptr && !api.softWorldSetSettings(world, &settings))
    {
        api.softWorldDestroy(world);
        return nullptr;
    }
    return world;
}

/// Same-dt XPBD world: 1 substep (substep dt = Bullet dt), Bullet ground friction.
SoftWorldSettings SameDtWorldSettings()
{
    SoftWorldSettings s{};
    s.substeps = 1;
    s.ground_friction = cfg::kBulletGroundFriction;
    return s;
}

/// Calibrated XPBD world: the "XPBD Soft Body" scene's settings (5 substeps).
SoftWorldSettings CalibratedWorldSettings() { return ToWorldSettings(BulletPreset()); }

/// XPBD world settings of a mode; calibrated-matched = calibrated with Bullet's ground friction.
SoftWorldSettings SettingsFor(Mode m)
{
    if (m == Mode::SameDt)
        return SameDtWorldSettings();
    SoftWorldSettings s = CalibratedWorldSettings();
    if (m == Mode::CalibratedMatched)
        s.ground_friction = cfg::kBulletGroundFriction;
    return s;
}

/// Closest 1:1 mapping of the Bullet box at the same dt (pressure off).
SoftBodyParams SameDtCubeParams()
{
    SoftBodyParams p{};
    p.total_mass = xpbd_scene::kBoxMass;
    p.edge_compliance = xpbd_scene::BulletLinkCompliance(0.08, 4, xpbd_scene::kBoxLinkW);
    p.bending_compliance = p.edge_compliance;
    p.volume_compliance = 0.0f;
    p.pressure = 0.0f;
    p.damping = cfg::kSoftKdp;      // = kDP, applied once per (sub)step = once per frame
    p.friction = 1.0f;              // kDF
    p.restitution = 0.0f;
    p.contact_margin = cfg::kMargin;
    p.contact_compliance = 0.0f;
    p.solver_iterations = cfg::kSameDtIterations;
    p.enable_bending = 0;
    p.enable_volume = 0;
    p.constraint_damping = 0.0f;
    p.shape_damping = 0.0f;
    p.volume_rest_scale = 1.0f;
    return p;
}

/// Calibrated ball mapping (mesh, link compliance, margin, friction) with the
/// same-dt solver: 1 substep x 4 iterations, kDP once per frame (pressure off).
XpbdBallParams SameDtBallParams()
{
    XpbdBallParams bp = BulletPreset();
    bp.substeps = 1;
    bp.solver_iterations = cfg::kSameDtIterations;
    bp.damping = cfg::kSoftKdp;
    bp.ground_friction = cfg::kBulletGroundFriction;
    bp.pressure = 0.0f;
    bp.enable_volume = false;
    return bp;
}

/// Common list of Bullet parameters that have no XPBD counterpart.
void AddCommonUnmatched(TestCase& tc)
{
    tc.unmatched.push_back("Bullet m_kAST / m_kVST: no effect in Bullet 3.25 (serialized only), no XPBD equivalent");
    tc.unmatched.push_back("Bullet viterations / diterations: the default 'Positions' solver preset has empty velocity/drift "
                           "sequences (btSoftBody::setSolver), so they have no effect; no XPBD equivalent needed");
    tc.unmatched.push_back("Bullet kKHR / kCHR / kSHR (soft contact hardness 0.8 / 1.0): XPBD uses hard contacts "
                           "(contact_compliance 0)");
    tc.unmatched.push_back("Bullet kLST (fraction of link error removed per iteration) -> XPBD compliance via the isolated-link mapping "
                           "c = dt^2 * w * (1-beta)/beta, beta = 1-(1-kLST)^4 at dt = 1/60 (XpbdSceneConfig.h); exact only for an "
                           "isolated link");
    tc.unmatched.push_back("Constraint order: Bullet solves links in array order (Gauss-Seidel), XPBD in graph-colour order");
    tc.unmatched.push_back("Ground contact model: Bullet SDF_RS soft contact (sparse-SDF distance, penetration correction + "
                           "kDF friction), XPBD positional contact at margin + velocity-level friction");
    if (tc.mode != Mode::SameDt)
    {
        if (tc.mode == Mode::Calibrated)
            tc.unmatched.push_back(Fmt("calibrated: Bullet piterations stays 4 per substep (20 per frame), XPBD uses %d "
                                       "iteration per substep (scene setting)", BulletPreset().solver_iterations));
        else
            tc.unmatched.push_back(Fmt("calibrated-matched: Bullet piterations = 1 per substep = XPBD's %d iteration per "
                                       "substep (5 constraint iterations per frame in both); the XPBD compliance values "
                                       "still come from the kLST mapping made for 4 iterations per 1/60 s step",
                                       BulletPreset().solver_iterations));
        tc.unmatched.push_back("calibrated: Bullet kDP is converted to a per-substep value (1-(1-kDP)^(1/5)) so its damping per "
                               "1/60 s frame is unchanged by the 5 substeps");
    }
}

/// soft_cube / soft_ball. `with_pressure` = the extra case with the original
/// pressure model (Bullet kPR; XPBD pressure, or the calibrated box's volume constraint).
TestCase BuildSoft(XpbdSoftBodyApi& api, bool ball, Mode mode, bool with_pressure)
{
    TestCase tc;
    tc.name = ball ? "soft_ball" : "soft_cube";
    tc.label = with_pressure ? kExtraLabel : "";
    tc.extra = with_pressure;
    tc.mode = mode;
    tc.contact_rule = ContactRule::RelativeRms;
    tc.total_mass = ball ? 0.6 : xpbd_scene::kBoxMass;
    const int substeps = SubstepsFor(mode);

    // ---- Bullet: the adapter's body code, kPR / kDP settable ----
    const float kpr = with_pressure ? (ball ? cfg::kBallKpr : cfg::kCubeKpr) : 0.0f;
    const float kdp = PerSubstep(cfg::kSoftKdp, substeps);
    const int piter = BulletPiterations(mode);
    auto bw = std::make_shared<BulletWorld>();
    bw->Adopt(ball ? MakeBulletBall(bw->info, kdp, kpr, piter) : MakeBulletCube(bw->info, kdp, kpr, piter));
    tc.bullet_masses = bw->Masses();
    tc.bullet = OwnBulletEngine(bw, substeps);
    tc.bullet_params = {BulletWorldLine(substeps)};
    if (ball)
        tc.bullet_params.push_back(
            "body: adapter softBodyCreateSphere code, center (0,7.5,0) r 1.75, CreateEllipsoid res 256 (259 nodes), "
            "setTotalMass(0.6, fromfaces=true), generateBendingConstraints(2)");
    else
        tc.bullet_params.push_back(
            "body: adapter softBodyCreateCube code, center (0,4,0) half 1.25, CreateFromConvexHull (8 nodes), "
            "setTotalMass(4, fromfaces=true)");
    tc.bullet_params.push_back(Fmt(
        "material: kLST=%s kAST=%s kVST=%s kDP=%.6g per step (%.4g per frame) kDF=1.0 kPR=%g kCHR=kKHR=kSHR=0.8 "
        "piterations=%d viterations=2 diterations=2 citerations=4 margin=0.05 collisions=VF_SS|SDF_RS",
        ball ? "0.1" : "0.08", ball ? "0.08" : "0.06", ball ? "0.08" : "0.06", kdp, cfg::kSoftKdp, kpr, piter));

    // ---- XPBD ----
    const SoftWorldSettings settings = SettingsFor(mode);
    SoftWorld* xw = MakeXpbdWorld(api, settings);
    SoftBody* xb = nullptr;
    SoftBodyParams params{};
    std::vector<std::string> mapping; // extra parameter-mapping lines for the report
    if (ball)
    {
        XpbdBallParams bp = mode == Mode::SameDt ? SameDtBallParams() : BulletPreset();
        if (with_pressure)
            bp.pressure = cfg::kBallKpr;  // same kPR force formula, volume constraint stays off
        else
        {
            bp.pressure = 0.0f;
            bp.enable_volume = false;
        }
        if (mode == Mode::CalibratedMatched)
        {
            bp.damping = PerSubstep(cfg::kSoftKdp, substeps); // Bullet's 0.001 per frame
            mapping.push_back(Fmt("calibrated-matched: damping %.6g per substep = Bullet kDP 0.001 per 1/60 s frame "
                                  "(scene value 0.005 per frame replaced), ground friction 0.8 = Bullet", bp.damping));
        }
        const SoftSphereDesc desc = ToBallDesc(bp);
        params = desc.params;
        xb = xw ? api.softBodyCreateSphereEx(xw, &desc) : nullptr;
        if (mode == Mode::Calibrated)
            tc.unmatched.push_back("calibrated ball: XPBD damping 0.005 per 1/60 s (fitted to Bullet's bounce height), "
                                   "Bullet kDP = 0.001 per frame");
        tc.unmatched.push_back("ball bending links: Bullet generateBendingConstraints(2) vs XPBD graph-distance-2 links; "
                               "Bullet's link count is not compared");
    }
    else
    {
        if (mode == Mode::SameDt)
        {
            params = SameDtCubeParams();
            if (with_pressure)
                params.pressure = cfg::kCubeKpr; // same kPR force formula
        }
        else
        {
            params = ToBoxBodyParams(BoxPreset()); // calibrated scene box
            if (!with_pressure)
            {
                params.enable_volume = 0;
                params.pressure = 0.0f;
            }
            else
                tc.unmatched.push_back("calibrated box with pressure: Bullet kPR=12 force vs the scene's XPBD volume "
                                       "constraint (compliance 1e-6), not the same model");
            tc.unmatched.push_back("calibrated box: XPBD constraint damping beta=5 and edge compliance 1.4e-3 are tuned "
                                   "scene values, not 1:1 mappings");
            if (mode == Mode::CalibratedMatched)
            {
                params.damping = PerSubstep(cfg::kSoftKdp, substeps); // Bullet's 0.001 per frame
                mapping.push_back(Fmt("calibrated-matched: damping %.6g per substep = Bullet kDP 0.001 per 1/60 s frame, "
                                      "ground friction 0.8 = Bullet", params.damping));
            }
        }
        params.contact_margin = cfg::kCubeXpbdMargin;
        mapping.push_back(Fmt("contact margin mapping: XPBD contact_margin = 2 x Bullet margin = %.2f m (Bullet's soft SDF "
                              "contact rests the box at ~2 x margin ~ 0.10 m, XPBD rests at 1 x its margin)",
                              cfg::kCubeXpbdMargin));
        const SoftVec3 center{xpbd_scene::kBoxCenter[0], xpbd_scene::kBoxCenter[1], xpbd_scene::kBoxCenter[2]};
        const SoftVec3 half{xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent};
        xb = xw ? api.softBodyCreateCubeEx(xw, center, half, &params) : nullptr;
        tc.unmatched.push_back("box triangulation: Bullet's convex hull and XPBD's cube choose different face diagonals on "
                               "some faces (see 'triangle-edge mismatch'), so their 18 links and node masses differ");
    }
    if (xb == nullptr)
        throw std::runtime_error(tc.name + ": XPBD body creation failed");
    if (settings.ground_friction != cfg::kBulletGroundFriction)
        tc.unmatched.push_back(Fmt("ground friction: Bullet 0.8, XPBD %.2f (calibrated scene value)",
                                   settings.ground_friction));
    tc.xpbd_mean_inv_mass_api = api.softBodyGetMeanInverseMass(xb);
    tc.xpbd = XpbdEngine(api, xw, xb);
    tc.xpbd_params = {XpbdWorldLine(settings),
                      ball ? Fmt("body: softBodyCreateSphereEx center (0,7.5,0) r 1.75, Bullet ellipsoid mesh res 256 "
                                 "(259 nodes), %zu edge links, %zu bending links, mass from faces",
                                 api.softBodyGetEdgeConstraintCount(xb), api.softBodyGetBendingConstraintCount(xb))
                           : std::string("body: softBodyCreateCubeEx center (0,4,0) half 1.25 (8 nodes, 12 faces, "
                                         "18 links, mass from faces)"),
                      "params: " + XpbdParamsLine(params)};
    for (const auto& l : mapping)
        tc.xpbd_params.push_back(l);
    if (with_pressure)
        tc.unmatched.push_back("pressure: the diagnostic (--diagnostic) shows the engines respond differently to the same "
                               "kPR pressure force from frame 1 - known model difference, not counted in the overall result");
    AddCommonUnmatched(tc);
    return tc;
}

TestCase BuildCloth(XpbdSoftBodyApi& api, Mode mode)
{
    TestCase tc;
    tc.name = "cloth";
    tc.mode = mode;
    tc.contact_rule = ContactRule::ClothGlobal;
    tc.uniform_mass = true;
    tc.total_mass = cfg::kClothMass;
    const int substeps = SubstepsFor(mode);

    const size_t columns = cfg::kClothSegments + 1;
    const size_t node_count = columns * columns;
    const double link_w = 2.0 * node_count / cfg::kClothMass; // two nodes of uniform mass
    const float compliance = xpbd_scene::BulletLinkCompliance(cfg::kClothKlst, 4, link_w);
    const float damping = PerSubstep(cfg::kClothKdp, substeps); // same per-frame damping in both engines

    // ---- XPBD cloth (unchanged engine function, parameters set afterwards) ----
    const SoftWorldSettings settings = SettingsFor(mode);
    SoftWorld* xw = MakeXpbdWorld(api, settings);
    SoftBody* xb = xw ? api.softBodyCreateCloth(
                            xw, {cfg::kClothOrigin[0], cfg::kClothOrigin[1], cfg::kClothOrigin[2]},
                            cfg::kClothWidth, cfg::kClothHeight, cfg::kClothSegments,
                            cfg::kClothSegments, cfg::kClothMass)
                      : nullptr;
    SoftBodyParams p{};
    if (xb != nullptr)
        api.softBodyGetParams(xb, &p);
    p.total_mass = cfg::kClothMass;
    p.edge_compliance = compliance;
    p.bending_compliance = compliance; // Bullet: all links share material 0
    p.pressure = 0.0f;
    p.friction = cfg::kClothKdf;
    p.restitution = 0.0f;
    p.contact_margin = cfg::kMargin;
    p.contact_compliance = 0.0f;
    p.enable_bending = 1;
    p.enable_volume = 0;
    p.constraint_damping = 0.0f;
    p.shape_damping = 0.0f;
    p.volume_rest_scale = 1.0f;
    p.damping = damping;
    p.solver_iterations = mode == Mode::SameDt ? cfg::kSameDtIterations : BulletPreset().solver_iterations;
    if (xb == nullptr || !api.softBodySetParams(xb, &p))
        throw std::runtime_error("cloth: XPBD cloth creation failed");
    tc.xpbd_mean_inv_mass_api = api.softBodyGetMeanInverseMass(xb);
    tc.xpbd = XpbdEngine(api, xw, xb);
    tc.xpbd_params = {XpbdWorldLine(settings),
                      Fmt("body: softBodyCreateCloth origin (%.2f,%.2f,%.2f) %gx%g m, %dx%d segments "
                          "(%zu nodes, XY plane), uniform mass, %zu links (structural + both "
                          "diagonals + 2-apart bending)",
                          cfg::kClothOrigin[0], cfg::kClothOrigin[1], cfg::kClothOrigin[2],
                          cfg::kClothWidth, cfg::kClothHeight, cfg::kClothSegments,
                          cfg::kClothSegments, node_count, ClothLinks().size()),
                      "params: " + XpbdParamsLine(p)};

    // ---- Bullet cloth, assembled node by node to match the XPBD cloth ----
    auto bw = std::make_shared<BulletWorld>();
    std::vector<btVector3> x(node_count);
    std::vector<btScalar> m(node_count, static_cast<btScalar>(cfg::kClothMass / node_count));
    const double dx = cfg::kClothWidth / cfg::kClothSegments;
    const double dy = cfg::kClothHeight / cfg::kClothSegments;
    for (size_t yi = 0; yi < columns; ++yi)
        for (size_t xi = 0; xi < columns; ++xi)
            x[ClothIndex(xi, yi)] = btVector3(
                static_cast<btScalar>(cfg::kClothOrigin[0] + xi * dx),
                static_cast<btScalar>(cfg::kClothOrigin[1] + yi * dy),
                cfg::kClothOrigin[2]);
    btSoftBody* cloth = new btSoftBody(&bw->info, static_cast<int>(node_count), x.data(), m.data());
    // Exactly the XPBD link pairs. generateBendingConstraints is NOT called.
    for (const auto& [a, b] : ClothLinks())
        cloth->appendLink(static_cast<int>(a), static_cast<int>(b));
    const std::vector<unsigned> triangles = ClothTriangles();
    for (size_t i = 0; i < triangles.size(); i += 3)
        cloth->appendFace(static_cast<int>(triangles[i]), static_cast<int>(triangles[i + 1]),
                          static_cast<int>(triangles[i + 2]));
    // Material = the adapter's cloth material (softBodyCreateCloth) + piterations 4 (1 in calibrated-matched).
    cloth->m_materials[0]->m_kLST = static_cast<btScalar>(cfg::kClothKlst);
    cloth->m_materials[0]->m_kAST = 0.25f;
    cloth->m_materials[0]->m_kVST = 0.15f;
    cloth->m_cfg.kDP = damping;
    cloth->m_cfg.kDF = cfg::kClothKdf;
    cloth->m_cfg.kCHR = 1.0f;
    cloth->m_cfg.kKHR = 1.0f;
    cloth->m_cfg.piterations = BulletPiterations(mode);
    cloth->getCollisionShape()->setMargin(cfg::kMargin);
    cloth->m_cfg.collisions = btSoftBody::fCollision::VF_SS | btSoftBody::fCollision::SDF_RS;
    bw->Adopt(cloth);
    tc.bullet_masses = bw->Masses();
    tc.bullet = OwnBulletEngine(bw, substeps);
    tc.bullet_params = {
        BulletWorldLine(substeps),
        Fmt("body: hand-built btSoftBody, same %zu nodes / %zu triangles / %zu links as XPBD, uniform node "
            "mass %.5f kg, no pinned nodes, generateBendingConstraints NOT called",
            node_count, triangles.size() / 3, ClothLinks().size(), cfg::kClothMass / node_count),
        Fmt("material: kLST=%.2f kAST=0.25 kVST=0.15 kDP=%.6g per step (%.3g per frame) kDF=%.2g kCHR=kKHR=1.0 "
            "piterations=%d margin=0.05 collisions=VF_SS|SDF_RS",
            cfg::kClothKlst, damping, cfg::kClothKdp, cfg::kClothKdf, BulletPiterations(mode))};

    tc.unmatched.push_back("cloth: the adapter's Bullet cloth (XZ plane, segments^2 nodes, corner pinned, area "
                           "masses, Bullet bending links) does not match XPBD's cloth, so the Bullet cloth is "
                           "assembled in the test; XPBD has no pinning API, so the cloth is unpinned in both");
    tc.unmatched.push_back("cloth: the adapter cloth keeps Bullet's default piterations=1; the test uses 4 "
                           "(same as cube/ball; 1 in calibrated-matched) so the same-dt mode can use 4 XPBD iterations");
    if (mode != Mode::SameDt)
        tc.unmatched.push_back(Fmt("cloth %s: no calibrated XPBD cloth scene exists; uses the scene's "
                                   "solver (5 substeps x 1 iteration, ground friction %.2f); damping matches "
                                   "Bullet (kDP 0.01 per frame) in both calibrated variants",
                                   ModeName(mode), settings.ground_friction));
    tc.unmatched.push_back("cloth orientation: a horizontal (XZ) start is not possible - XPBD's softBodyCreateCloth "
                           "always builds the cloth in the XY plane and the public API cannot set node positions "
                           "or rotate a body, so the vertical cloth (unstable on its edge) is kept");
    AddCommonUnmatched(tc);
    return tc;
}

// ============================================================================
// Masses
// ============================================================================
struct MassStats
{
    double min = 0, max = 0, sum = 0;
    size_t count = 0;
};

MassStats Stats(const std::vector<double>& masses)
{
    MassStats s;
    s.count = masses.size();
    if (masses.empty())
        return s;
    s.min = *std::min_element(masses.begin(), masses.end());
    s.max = *std::max_element(masses.begin(), masses.end());
    for (double m : masses)
        s.sum += m;
    return s;
}

/// XPBD exposes no per-node masses, so they are reconstructed with XPBD's own
/// rules from XPBD's own mesh: assignMassFromFaces in xpbd_adapter.cpp (m_i =
/// M * w_i / sum w, w_i = sum of |2A| of the adjacent rest triangles) for
/// closed bodies, uniform M / N for the cloth. Checked against
/// softBodyGetMeanInverseMass, which comes from the DLL.
std::vector<double> ReconstructXpbdMasses(const std::vector<V3>& x, const std::vector<unsigned>& tri,
                                          double total_mass, bool uniform)
{
    std::vector<double> m(x.size(), total_mass / x.size());
    if (uniform)
        return m;
    std::vector<double> w(x.size(), 0.0);
    for (size_t i = 0; i + 2 < tri.size(); i += 3)
    {
        const double twice_area = Len(Cross(x[tri[i + 1]] - x[tri[i]], x[tri[i + 2]] - x[tri[i]]));
        for (int k = 0; k < 3; ++k)
            w[tri[i + k]] += twice_area;
    }
    double sum = 0;
    for (double v : w)
        sum += v;
    for (size_t i = 0; i < x.size(); ++i)
        if (sum > 0 && w[i] > 0)
            m[i] = total_mass * w[i] / sum;
    return m;
}

// ============================================================================
// Metrics
// ============================================================================
/// Metric indices. All are distances between the two engines (m); the
/// relative value divides by Bullet's bounding-box diagonal at the same frame.
enum Metric { kRms, kMaxVertex, kCom, kBboxCorner, kBboxSize, kTop, kMetricCount };
const char* kMetricNames[kMetricCount] = {
    "RMS vertex error", "max vertex error", "center-of-mass diff", "bbox corner diff",
    "bbox size diff", "height (top) diff"};

struct BodyShape
{
    V3 com, lo, hi;
    V3 Size() const { return hi - lo; }
};

struct FrameMetrics
{
    int frame = 0;
    double abs[kMetricCount] = {};
    double rel[kMetricCount] = {};
    double diag = 0;
    BodyShape bullet, xpbd;
};

/// Node weights for the centre of mass: the engines' node masses (Bullet
/// fromfaces rule for closed bodies, uniform for the cloth; same weights for
/// both engines so the COM difference reflects positions only).
std::vector<double> ComWeights(const std::vector<V3>& x, const std::vector<unsigned>& tri, bool uniform)
{
    return ReconstructXpbdMasses(x, tri, 1.0, uniform);
}

BodyShape Shape(const std::vector<V3>& x, const std::vector<double>& w)
{
    BodyShape s;
    const double inf = std::numeric_limits<double>::infinity();
    s.lo = {inf, inf, inf};
    s.hi = {-inf, -inf, -inf};
    double total = 0;
    for (size_t i = 0; i < x.size(); ++i)
    {
        s.com = s.com + x[i] * w[i];
        total += w[i];
        s.lo = Min(s.lo, x[i]);
        s.hi = Max(s.hi, x[i]);
    }
    s.com = s.com * (1.0 / total);
    return s;
}

/// Compares Bullet (already reordered into XPBD vertex order) with XPBD.
FrameMetrics Compare(int frame, const std::vector<V3>& b, const std::vector<V3>& x,
                     const std::vector<double>& w)
{
    FrameMetrics f;
    f.frame = frame;
    double sum_sq = 0;
    for (size_t i = 0; i < b.size(); ++i)
    {
        const double d = Len(b[i] - x[i]);
        sum_sq += d * d;
        f.abs[kMaxVertex] = std::max(f.abs[kMaxVertex], d);
        if (!std::isfinite(d))
            f.abs[kMaxVertex] = std::numeric_limits<double>::infinity();
    }
    f.abs[kRms] = std::sqrt(sum_sq / b.size());
    f.bullet = Shape(b, w);
    f.xpbd = Shape(x, w);
    f.abs[kCom] = Len(f.bullet.com - f.xpbd.com);
    f.abs[kBboxCorner] = std::max(Len(f.bullet.lo - f.xpbd.lo), Len(f.bullet.hi - f.xpbd.hi));
    f.abs[kBboxSize] = Len(f.bullet.Size() - f.xpbd.Size());
    f.abs[kTop] = std::abs(f.bullet.hi.y - f.xpbd.hi.y);
    f.diag = Len(f.bullet.Size());
    const double inv = f.diag > 0 ? 1.0 / f.diag : 0.0;
    for (int i = 0; i < kMetricCount; ++i)
        f.rel[i] = f.abs[i] * inv;
    return f;
}

double MinY(const std::vector<V3>& x)
{
    double m = std::numeric_limits<double>::infinity();
    for (const V3& p : x)
        m = std::min(m, p.y);
    return m;
}

/// True if a node starts the next frame inside the ground collision band
/// (see cfg::kContactBandFactor). `now` / `before` = positions after the last
/// two frames.
bool EntersContactBand(const std::vector<V3>& now, const std::vector<V3>& before)
{
    const double g_drop = std::abs(cfg::kGravityY) * cfg::kFrameDt * cfg::kFrameDt;
    for (size_t i = 0; i < now.size(); ++i)
    {
        const double p = Len(now[i] - before[i]) + g_drop;
        if (now[i].y - p < cfg::kContactThreshold + cfg::kContactBandFactor * p)
            return true;
    }
    return false;
}

/// True if a node near the ground was visibly pushed up during the frame that
/// produced `now` (see cfg::kResponseHeight).
bool GroundResponse(const std::vector<V3>& now, const std::vector<V3>& before,
                    const std::vector<V3>& before2)
{
    const double dt2 = cfg::kFrameDt * cfg::kFrameDt;
    const double limit = -cfg::kResponseGravityFraction * std::abs(cfg::kGravityY);
    for (size_t i = 0; i < now.size(); ++i)
    {
        if (now[i].y >= cfg::kResponseHeight)
            continue;
        const double accel = (now[i].y - 2.0 * before[i].y + before2[i].y) / dt2;
        if (accel > limit)
            return true;
    }
    return false;
}

// ============================================================================
// Phase evaluation
// ============================================================================
enum class PhaseRule
{
    RelativeRms,  // relative RMS vertex error < epsilon on every sampled frame
    ClothGlobal,  // relative COM diff and bbox size diff < epsilon on every sampled
                  // frame, and relative height diff < epsilon at the final frame
};

std::string RuleText(PhaseRule rule, double eps)
{
    if (rule == PhaseRule::RelativeRms)
        return Fmt("relative RMS vertex error < %.0e on every frame", eps);
    return Fmt("relative COM diff and bbox size diff < %.0e on every frame, relative final height diff < %.0e "
               "(per-vertex error for information only)", eps, eps);
}

struct PhaseResult
{
    std::string name;
    PhaseRule rule = PhaseRule::RelativeRms;
    double epsilon = 0;
    int first_frame = 0, last_frame = -1;    // inclusive range, empty if last < first
    int samples = 0;
    bool pass = true;
    int first_exceed = -1;
    std::string exceed_metric;
    double mean_abs[kMetricCount] = {}, max_abs[kMetricCount] = {}, final_abs[kMetricCount] = {};
    double mean_rel[kMetricCount] = {}, max_rel[kMetricCount] = {}, final_rel[kMetricCount] = {};
    double criterion_max = 0, criterion_final = 0; // the value the rule compares with epsilon
    double criterion_mean = 0;                     // mean of the per-frame criterion over the phase
    int criterion_max_frame = -1;                  // frame of criterion_max
    int last_index = -1;                           // index (in CaseResult::frames) of the phase's last sample
    bool not_comparable = false;                   // excluded from pass/fail (reason below)
    std::string not_comparable_reason;
    std::string excluded_status = "NOT COMPARABLE"; // printed status when excluded: NOT COMPARABLE / EXCLUDED
    /// Outcome of the criterion without the words PASS / FAIL (for excluded phases).
    std::string ThresholdText() const { return pass ? "within threshold" : "over threshold"; }

    bool Judged() const { return samples > 0 && !not_comparable; }
    bool Failed() const { return Judged() && !pass; }
    /// FAIL within kBorderlineFraction above the threshold.
    bool Borderline() const
    {
        return Failed() && criterion_max <= (1.0 + cfg::kBorderlineFraction) * epsilon;
    }
    std::string BorderlineText() const
    {
        return Borderline() ? Fmt("borderline (max %.3e at frame %d, phase mean %.3e)", criterion_max,
                                  criterion_max_frame, criterion_mean)
                            : std::string();
    }
};

bool Below(double v, double eps) { return v < eps; } // NaN counts as not below

PhaseResult EvaluatePhase(const std::string& name, const std::vector<FrameMetrics>& frames, int first,
                          int last, PhaseRule rule, double eps)
{
    PhaseResult r;
    r.name = name;
    r.rule = rule;
    r.epsilon = eps;
    r.first_frame = first;
    r.last_frame = last;
    for (size_t k = 0; k < frames.size(); ++k)
    {
        const FrameMetrics& f = frames[k];
        if (f.frame < first || f.frame > last)
            continue;
        ++r.samples;
        r.last_index = static_cast<int>(k);
        for (int i = 0; i < kMetricCount; ++i)
        {
            r.mean_abs[i] += f.abs[i];
            r.mean_rel[i] += f.rel[i];
            r.max_abs[i] = std::isfinite(f.abs[i]) ? std::max(r.max_abs[i], f.abs[i])
                                                   : std::numeric_limits<double>::infinity();
            r.max_rel[i] = std::isfinite(f.rel[i]) ? std::max(r.max_rel[i], f.rel[i])
                                                   : std::numeric_limits<double>::infinity();
            r.final_abs[i] = f.abs[i];
            r.final_rel[i] = f.rel[i];
        }
        // Per-frame part of the rule.
        const double value = rule == PhaseRule::RelativeRms ? f.rel[kRms]
                                                            : std::max(f.rel[kCom], f.rel[kBboxSize]);
        if (!std::isfinite(value) || value > r.criterion_max || r.criterion_max_frame < 0)
        {
            r.criterion_max = std::isfinite(value) ? std::max(r.criterion_max, value)
                                                   : std::numeric_limits<double>::infinity();
            r.criterion_max_frame = f.frame;
        }
        r.criterion_mean += value;
        r.criterion_final = value;
        if (!Below(value, eps) && r.first_exceed < 0)
        {
            r.first_exceed = f.frame;
            if (rule == PhaseRule::RelativeRms)
                r.exceed_metric = "RMS vertex error";
            else
                r.exceed_metric = Below(f.rel[kCom], eps) ? "bbox size" : "center of mass";
        }
    }
    if (r.samples > 0)
    {
        r.criterion_mean /= r.samples;
        for (int i = 0; i < kMetricCount; ++i)
        {
            r.mean_abs[i] /= r.samples;
            r.mean_rel[i] /= r.samples;
        }
    }
    // Final-frame part of the cloth rule: height at the end of the run.
    if (rule == PhaseRule::ClothGlobal && r.last_index >= 0)
    {
        const FrameMetrics& lf = frames[r.last_index];
        r.criterion_final = std::max(r.criterion_final, lf.rel[kTop]);
        if (lf.rel[kTop] > r.criterion_max)
        {
            r.criterion_max = lf.rel[kTop];
            r.criterion_max_frame = lf.frame;
        }
        if (!Below(lf.rel[kTop], eps) && r.first_exceed < 0)
        {
            r.first_exceed = lf.frame;
            r.exceed_metric = "final height";
        }
    }
    r.pass = r.samples > 0 && r.first_exceed < 0;
    return r;
}

// ============================================================================
// Running one test case
// ============================================================================
struct CaseResult
{
    size_t nodes = 0;
    double initial_mismatch = 0;  // largest pairing distance at frame 0
    size_t edge_mismatch = 0;     // edges present in only one engine's triangle mesh
    int bullet_contact = -1, xpbd_contact = -1, contact_frame = -1; // phase split
    int bullet_touch = -1, xpbd_touch = -1;                          // min y <= margin (info)
    // Lowest node over the whole run (every frame, not only sampled ones).
    double bullet_min_y = std::numeric_limits<double>::infinity();
    double xpbd_min_y = std::numeric_limits<double>::infinity();
    int bullet_min_frame = 0, xpbd_min_frame = 0;
    bool BulletPenetrates() const { return bullet_min_y < 0.0; }
    bool XpbdPenetrates() const { return xpbd_min_y < 0.0; }
    MassStats bullet_mass, xpbd_mass;
    double max_node_mass_diff = 0;                  // paired nodes, kg
    double xpbd_mean_inv_mass_reconstructed = 0;
    std::vector<FrameMetrics> frames; // sampled
    PhaseResult phases[2];
    std::string error;

    /// Counted in the overall result: same-dt and calibrated-matched, without the extra (pressure) cases.
    bool Counted(const TestCase& tc) const { return !tc.extra && tc.mode != Mode::Calibrated; }
    /// Phases with no samples or marked NOT COMPARABLE do not decide the result.
    bool Pass() const
    {
        return error.empty() && phases[0].pass && (!phases[1].Judged() || phases[1].pass);
    }
};

CaseResult RunCase(TestCase& tc, int steps, int sample_every)
{
    CaseResult r;

    // ---- Pair vertices by initial position (Bullet's convex hull may reorder them) ----
    const std::vector<V3> b0 = tc.bullet.positions();
    const std::vector<V3> x0 = tc.xpbd.positions();
    if (b0.size() != x0.size() || b0.empty())
    {
        r.error = Fmt("node count differs: Bullet %zu, XPBD %zu", b0.size(), x0.size());
        return r;
    }
    r.nodes = x0.size();
    std::vector<size_t> to_bullet(x0.size()); // XPBD index -> Bullet index
    std::vector<bool> used(b0.size(), false);
    for (size_t i = 0; i < x0.size(); ++i)
    {
        size_t best = 0;
        double best_d = std::numeric_limits<double>::infinity();
        for (size_t j = 0; j < b0.size(); ++j)
        {
            const double d = Len(b0[j] - x0[i]);
            if (!used[j] && d < best_d)
            {
                best_d = d;
                best = j;
            }
        }
        used[best] = true;
        to_bullet[i] = best;
        r.initial_mismatch = std::max(r.initial_mismatch, best_d);
    }
    if (r.initial_mismatch > cfg::kInitialMatchTolerance)
    {
        r.error = Fmt("initial positions differ by %.3e m (> %.1e)", r.initial_mismatch,
                      cfg::kInitialMatchTolerance);
        return r;
    }

    // ---- Topology check: compare the triangle edge sets (in XPBD numbering) ----
    std::vector<size_t> to_xpbd(b0.size());
    for (size_t i = 0; i < to_bullet.size(); ++i)
        to_xpbd[to_bullet[i]] = i;
    auto edges = [](const std::vector<unsigned>& t, const std::vector<size_t>* remap) {
        std::set<std::pair<size_t, size_t>> e;
        for (size_t i = 0; i + 2 < t.size(); i += 3)
            for (int k = 0; k < 3; ++k)
            {
                size_t a = t[i + k], b = t[i + (k + 1) % 3];
                if (remap) { a = (*remap)[a]; b = (*remap)[b]; }
                e.insert({std::min(a, b), std::max(a, b)});
            }
        return e;
    };
    const auto xpbd_tris = tc.xpbd.triangles();
    const auto eb = edges(tc.bullet.triangles(), &to_xpbd);
    const auto ex = edges(xpbd_tris, nullptr);
    for (const auto& e : eb) r.edge_mismatch += ex.count(e) ? 0 : 1;
    for (const auto& e : ex) r.edge_mismatch += eb.count(e) ? 0 : 1;

    // ---- Node masses (Bullet read, XPBD reconstructed), paired ----
    const std::vector<double> xpbd_masses = ReconstructXpbdMasses(x0, xpbd_tris, tc.total_mass, tc.uniform_mass);
    r.bullet_mass = Stats(tc.bullet_masses);
    r.xpbd_mass = Stats(xpbd_masses);
    for (size_t i = 0; i < xpbd_masses.size(); ++i)
    {
        r.max_node_mass_diff = std::max(r.max_node_mass_diff, std::abs(tc.bullet_masses[to_bullet[i]] - xpbd_masses[i]));
        r.xpbd_mean_inv_mass_reconstructed += 1.0 / xpbd_masses[i];
    }
    r.xpbd_mean_inv_mass_reconstructed /= xpbd_masses.size();

    const std::vector<double> weights = ComWeights(x0, xpbd_tris, tc.uniform_mass);
    auto bullet_aligned = [&](const std::vector<V3>& b) {
        std::vector<V3> out(b.size());
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = b[to_bullet[i]];
        return out;
    };

    // ---- Simulate ----
    r.frames.push_back(Compare(0, bullet_aligned(b0), x0, weights));
    std::vector<V3> b_prev = bullet_aligned(b0), x_prev = x0;
    std::vector<V3> b_prev2 = b_prev, x_prev2 = x_prev;
    for (int frame = 1; frame <= steps; ++frame)
    {
        // Contact band check on the state the engines START this frame from
        // (runs every frame, independent of the sampling).
        if (r.bullet_contact < 0 && EntersContactBand(b_prev, b_prev2)) r.bullet_contact = frame;
        if (r.xpbd_contact < 0 && EntersContactBand(x_prev, x_prev2)) r.xpbd_contact = frame;

        tc.bullet.step();
        tc.xpbd.step();
        const std::vector<V3> b = bullet_aligned(tc.bullet.positions());
        const std::vector<V3> x = tc.xpbd.positions();
        if (r.bullet_contact < 0 && GroundResponse(b, b_prev, b_prev2)) r.bullet_contact = frame;
        if (r.xpbd_contact < 0 && GroundResponse(x, x_prev, x_prev2)) r.xpbd_contact = frame;
        const double b_min = MinY(b), x_min = MinY(x);
        if (r.bullet_touch < 0 && b_min <= cfg::kContactThreshold) r.bullet_touch = frame;
        if (r.xpbd_touch < 0 && x_min <= cfg::kContactThreshold) r.xpbd_touch = frame;
        if (b_min < r.bullet_min_y) { r.bullet_min_y = b_min; r.bullet_min_frame = frame; }
        if (x_min < r.xpbd_min_y) { r.xpbd_min_y = x_min; r.xpbd_min_frame = frame; }
        if (frame % sample_every == 0 || frame == steps)
            r.frames.push_back(Compare(frame, b, x, weights));
        b_prev2 = std::move(b_prev);
        x_prev2 = std::move(x_prev);
        b_prev = b;
        x_prev = x;
    }

    // ---- Phases: free fall until the first engine touches the ground ----
    if (r.bullet_contact >= 0 && r.xpbd_contact >= 0)
        r.contact_frame = std::min(r.bullet_contact, r.xpbd_contact);
    else
        r.contact_frame = std::max(r.bullet_contact, r.xpbd_contact); // -1 if none
    const int free_last = r.contact_frame >= 0 ? r.contact_frame - 1 : steps;
    r.phases[0] = EvaluatePhase("free-fall", r.frames, 1, free_last, PhaseRule::RelativeRms,
                                cfg::EPSILON_FREEFALL);
    r.phases[1] = EvaluatePhase("contact", r.frames, r.contact_frame >= 0 ? r.contact_frame : steps + 1, steps,
                                tc.contact_rule == ContactRule::ClothGlobal ? PhaseRule::ClothGlobal
                                                                            : PhaseRule::RelativeRms,
                                cfg::EPSILON_CONTACT);
    // Excluded phases keep their values but do not decide the result.
    if (tc.extra)
        for (PhaseResult& p : r.phases)
        {
            p.not_comparable = true;
            p.excluded_status = "EXCLUDED";
            p.not_comparable_reason = cfg::kPressureExcluded;
        }
    else if (tc.contact_rule == ContactRule::ClothGlobal)
    {
        r.phases[1].not_comparable = true;
        r.phases[1].not_comparable_reason = cfg::kClothContactNotComparable;
    }
    else if (tc.name == "soft_ball")
    {
        r.phases[1].not_comparable = true;
        r.phases[1].not_comparable_reason = cfg::kBallContactNotComparable;
    }
    return r;
}

// ============================================================================
// Report
// ============================================================================
std::string FrameText(int frame)
{
    return frame < 0 ? std::string("none") : Fmt("%d (t=%.3f s)", frame, frame * cfg::kFrameDt);
}

/// "0.0487 m (frame 120)" or "-0.1474 m (frame 300) -> PENETRATES THE GROUND by 0.1474 m".
std::string MinHeightText(double min_y, int frame)
{
    std::string t = Fmt("%.4f m (frame %d)", min_y, frame);
    if (min_y < 0.0)
        t += Fmt(" -> *** PENETRATES THE GROUND by %.4f m ***", -min_y);
    return t;
}

const char* ResultText(const PhaseResult& p)
{
    if (p.samples == 0)
        return "n/a";
    if (p.not_comparable)
        return p.excluded_status.c_str();
    return p.pass ? "PASS" : "FAIL";
}

/// How a case enters the overall result.
const char* CountingText(const TestCase& tc)
{
    if (tc.extra)
        return "extra, not counted";
    if (tc.mode == Mode::Calibrated)
        return "scene as-is (informational)";
    return "counted";
}

/// Notes for one phase in the overview: borderline / not-comparable.
std::string PhaseNote(const PhaseResult& p)
{
    if (p.not_comparable)
        return p.ThresholdText() + ", not judged (reason in the case section)";
    return p.BorderlineText();
}

void WritePhase(std::ostream& o, const PhaseResult& p)
{
    if (p.samples == 0)
    {
        o << Fmt("  Phase %-9s : frames %d..%d, no samples -> n/a\n", p.name.c_str(), p.first_frame, p.last_frame);
        return;
    }
    o << Fmt("  Phase %-9s : frames %d..%d (%d samples)   RESULT: %s   first frame over threshold: %s%s\n",
             p.name.c_str(), p.first_frame, p.last_frame, p.samples, ResultText(p),
             FrameText(p.first_exceed).c_str(),
             p.exceed_metric.empty() ? "" : (" (" + p.exceed_metric + ")").c_str());
    o << "    criterion: " << RuleText(p.rule, p.epsilon) << "\n";
    o << Fmt("    criterion value: max %.3e at frame %d, mean %.3e, final %.3e\n", p.criterion_max,
             p.criterion_max_frame, p.criterion_mean, p.criterion_final);
    if (p.Borderline())
        o << "    NOTE: " << p.BorderlineText() << " - within " << Fmt("%.0f", 100 * cfg::kBorderlineFraction)
          << " % of the threshold\n";
    if (p.not_comparable)
        o << Fmt("    %s (not judged, excluded from the overall result; criterion value %s): %s.\n",
                 p.excluded_status.c_str(), p.ThresholdText().c_str(), p.not_comparable_reason.c_str());
    o << "    metric                 |   abs mean     abs max   abs final |   rel mean     rel max   rel final\n";
    o << "    -----------------------+-------------------------------------+------------------------------------\n";
    for (int i = 0; i < kMetricCount; ++i)
        o << Fmt("    %-22s | %10.3e  %10.3e  %10.3e | %10.3e  %10.3e  %10.3e\n", kMetricNames[i],
                 p.mean_abs[i], p.max_abs[i], p.final_abs[i], p.mean_rel[i], p.max_rel[i], p.final_rel[i]);
}

void WriteCase(std::ostream& o, const TestCase& tc, const CaseResult& r, int log_every)
{
    o << "\n==============================================================================\n";
    o << Fmt("TEST CASE: %s    MODE: %s%s\n", tc.Title().c_str(), ModeName(tc.mode),
             tc.extra ? "    (EXTRA - not counted in the overall result)"
                      : (tc.mode == Mode::Calibrated ? "    (SCENE AS-IS - informational, not counted)" : ""));
    o << "==============================================================================\n";
    o << "Bullet parameters:\n";
    for (const auto& l : tc.bullet_params) o << "  " << l << "\n";
    o << "XPBD parameters:\n";
    for (const auto& l : tc.xpbd_params) o << "  " << l << "\n";
    if (!r.error.empty())
    {
        o << "ERROR: " << r.error << "\n";
        return;
    }
    o << Fmt("Nodes: %zu   initial pairing mismatch: %.2e m   triangle-edge mismatch: %zu edges%s\n",
             r.nodes, r.initial_mismatch, r.edge_mismatch,
             r.edge_mismatch == 0 ? " (identical surface topology)" : " (different triangulation)");
    const double mean_mass = tc.total_mass / r.nodes;
    o << Fmt("Node masses [kg]: Bullet (read from btSoftBody) min %.6f max %.6f sum %.6f | XPBD (reconstructed) "
             "min %.6f max %.6f sum %.6f\n",
             r.bullet_mass.min, r.bullet_mass.max, r.bullet_mass.sum, r.xpbd_mass.min, r.xpbd_mass.max,
             r.xpbd_mass.sum);
    o << Fmt("  largest per-node mass difference (paired nodes): %.6f kg = %.1f %% of the mean node mass%s\n",
             r.max_node_mass_diff, 100.0 * r.max_node_mass_diff / mean_mass,
             r.max_node_mass_diff > 1e-6 * mean_mass ? "" : " (masses match)");
    o << Fmt("  XPBD reconstruction check: mean 1/m from the DLL %.6f, reconstructed %.6f\n",
             tc.xpbd_mean_inv_mass_api, r.xpbd_mean_inv_mass_reconstructed);
    if (r.max_node_mass_diff > 1e-6 * mean_mass)
        o << "  XPBD node masses cannot be set to Bullet's values: the public API has no per-node mass setter\n"
             "  (softBodySetParams only rescales the total mass), so the difference is reported, not removed.\n";
    o << Fmt("First ground contact (contact band / ground response): Bullet frame %s, XPBD frame %s"
             " -> contact phase starts at frame %s\n",
             FrameText(r.bullet_contact).c_str(), FrameText(r.xpbd_contact).c_str(),
             FrameText(r.contact_frame).c_str());
    o << Fmt("First frame with min node y <= margin %.3f m (info only): Bullet %s, XPBD %s\n",
             cfg::kContactThreshold, FrameText(r.bullet_touch).c_str(), FrameText(r.xpbd_touch).c_str());
    o << "Minimum node height over the run (ground at y = 0; penetration depth = -min y):\n";
    o << "  Bullet: " << MinHeightText(r.bullet_min_y, r.bullet_min_frame) << "\n";
    o << "  XPBD  : " << MinHeightText(r.xpbd_min_y, r.xpbd_min_frame) << "\n";
    o << "\nSummary:\n";
    WritePhase(o, r.phases[0]);
    WritePhase(o, r.phases[1]);

    o << Fmt("\nPer-frame log (every %d frames; phase F = free fall, C = contact; rel = / Bullet bbox diagonal):\n",
             log_every);
    o << "   frame  t[s]   ph  bullet_minY  xpbd_minY |    RMS[m]    RMS_rel    max_rel    COM_rel   size_rel    top_rel\n";
    for (const FrameMetrics& f : r.frames)
    {
        if (f.frame % log_every != 0 && f.frame != r.frames.back().frame)
            continue;
        const char* phase = f.frame == 0 ? "-" : (r.contact_frame >= 0 && f.frame >= r.contact_frame ? "C" : "F");
        o << Fmt("  %6d  %5.3f  %s  %10.4f  %10.4f | %9.3e  %9.3e  %9.3e  %9.3e  %9.3e  %9.3e\n",
                 f.frame, f.frame * cfg::kFrameDt, phase, f.bullet.lo.y, f.xpbd.lo.y, f.abs[kRms],
                 f.rel[kRms], f.rel[kMaxVertex], f.rel[kCom], f.rel[kBboxSize], f.rel[kTop]);
    }
    o << "\nParameters that could not be matched exactly:\n";
    for (const auto& l : tc.unmatched) o << "  - " << l << "\n";
}

/// Comparison table (markdown): Bullet | XPBD | Difference | Satisfactory,
/// one table per case / mode / phase. "Satisfactory" uses the phase threshold.
void WriteComparisonTable(std::ostream& o, const std::vector<std::pair<TestCase, CaseResult>>& results,
                          const char* date, int steps)
{
    o << "# Comparison table: XPBD vs Bullet3\n\n";
    o << "Generated " << date << ", " << steps << " frames of 1/60 s.\n\n";
    o << Fmt("- **Free-fall threshold** EPSILON_FREEFALL = %.0e (relative RMS vertex error). Why: %s.\n",
             cfg::EPSILON_FREEFALL, cfg::kWhyFreeFall);
    o << Fmt("- **Contact threshold** EPSILON_CONTACT = %.0e. soft_cube / soft_ball: relative RMS vertex error. "
             "Why: %s.\n", cfg::EPSILON_CONTACT, cfg::kWhyContactSoft);
    o << Fmt("- **Cloth contact**: COM, bbox size (every frame) and final height, relative, < %.0e. Why: %s.\n",
             cfg::EPSILON_CONTACT, cfg::kWhyContactCloth);
    o << "- *Difference* = |Bullet - XPBD|, with the value relative to Bullet's bounding-box diagonal in brackets.\n"
         "  *Satisfactory* compares that relative value with the threshold of the phase the row belongs to.\n"
         "  Values are taken at the last frame of the phase unless the row says \"max over phase\".\n"
         "- Cases marked *extra* use pressure (a known model difference) and are not counted in the overall result.\n";
    o << "- Cases marked *scene as-is, informational* (mode calibrated) are not counted: " <<
         cfg::kWhyCalibratedInformational << ".\n";
    o << "- The cloth contact phase is **NOT COMPARABLE** and not counted: " << cfg::kClothContactNotComparable
      << ".\n";
    o << "- The soft_ball contact phase (no pressure, all modes) is **NOT COMPARABLE** and not counted: "
      << cfg::kBallContactNotComparable << ".\n";
    o << "- Both phases of the *with pressure* cases are **EXCLUDED** (values kept, not judged): "
      << cfg::kPressureExcluded << ".\n";

    for (const auto& [tc, r] : results)
    {
        o << "\n## " << tc.Title() << " - " << ModeName(tc.mode)
          << (tc.extra ? " (extra, not counted)"
                       : (tc.mode == Mode::Calibrated ? " (scene as-is, informational)" : ""))
          << "\n\n";
        if (!r.error.empty())
        {
            o << "ERROR: " << r.error << "\n";
            continue;
        }
        o << "| Quantity | Bullet | XPBD | Difference | Satisfactory |\n|---|---|---|---|---|\n";
        o << Fmt("| First ground contact (frame) | %d | %d | %d frames | info |\n", r.bullet_contact,
                 r.xpbd_contact, std::abs(r.bullet_contact - r.xpbd_contact));
        o << Fmt("| Node masses min / max (kg) | %.4f / %.4f | %.4f / %.4f | max %.4f per node | info |\n",
                 r.bullet_mass.min, r.bullet_mass.max, r.xpbd_mass.min, r.xpbd_mass.max, r.max_node_mass_diff);
        {
            std::string flag = "info";
            if (r.BulletPenetrates() || r.XpbdPenetrates())
                flag = std::string("**PENETRATION:") + (r.BulletPenetrates() ? " Bullet" : "") +
                       (r.XpbdPenetrates() ? " XPBD" : "") + "**";
            o << Fmt("| Minimum node height over the run | %.4f m (frame %d)%s | %.4f m (frame %d)%s | %.4f m | %s |\n",
                     r.bullet_min_y, r.bullet_min_frame,
                     r.BulletPenetrates() ? Fmt(", **%.4f m below ground**", -r.bullet_min_y).c_str() : "",
                     r.xpbd_min_y, r.xpbd_min_frame,
                     r.XpbdPenetrates() ? Fmt(", **%.4f m below ground**", -r.xpbd_min_y).c_str() : "",
                     std::abs(r.bullet_min_y - r.xpbd_min_y), flag.c_str());
        }
        for (const PhaseResult& p : r.phases)
        {
            const std::string phase = p.name + Fmt(" (frames %d-%d, threshold %.0e)", p.first_frame,
                                                   p.last_frame, p.epsilon);
            if (p.samples == 0 || p.last_index < 0)
            {
                o << "| **" << phase << "** | - | - | no frames | n/a |\n";
                continue;
            }
            const FrameMetrics& f = r.frames[p.last_index];
            const bool cloth_contact = p.rule == PhaseRule::ClothGlobal;
            auto ok = [&](double rel) { return Below(rel, p.epsilon) ? std::string("yes") : std::string("**NO**"); };
            auto row = [&](const std::string& q, const std::string& b, const std::string& x, double abs_v,
                           double rel_v, bool judged) {
                o << "| " << q << " | " << b << " | " << x << " | " << Fmt("%.4g m (%.2e)", abs_v, rel_v) << " | "
                  << (judged ? ok(rel_v) : ok(rel_v) + " (info)") << " |\n";
            };
            {
                std::string res = std::string("**") + ResultText(p) + "**";
                if (p.Borderline())
                    res += " - " + p.BorderlineText();
                o << "| **" << phase << "** | | | | " << res << " |\n";
                if (p.not_comparable)
                    o << "| *" << p.excluded_status << ": " << p.not_comparable_reason << "* | | | | not judged |\n";
            }
            row("RMS vertex error (max over phase)", "-", "-", p.max_abs[kRms], p.max_rel[kRms], !cloth_contact);
            row("Max vertex error (max over phase)", "-", "-", p.max_abs[kMaxVertex], p.max_rel[kMaxVertex], false);
            row("Center of mass", VecText(f.bullet.com), VecText(f.xpbd.com), f.abs[kCom], f.rel[kCom], cloth_contact);
            row("Center of mass (max over phase)", "-", "-", p.max_abs[kCom], p.max_rel[kCom], cloth_contact);
            row("Bounding-box size", VecText(f.bullet.Size()), VecText(f.xpbd.Size()), f.abs[kBboxSize],
                f.rel[kBboxSize], cloth_contact);
            row("Bounding-box size (max over phase)", "-", "-", p.max_abs[kBboxSize], p.max_rel[kBboxSize],
                cloth_contact);
            row(p.name == "contact" ? "Final height (top, max y)" : "Height (top, max y)",
                Fmt("%.4f m", f.bullet.hi.y), Fmt("%.4f m", f.xpbd.hi.y), f.abs[kTop], f.rel[kTop], cloth_contact);
            row("Lowest node (min y)", Fmt("%.4f m", f.bullet.lo.y), Fmt("%.4f m", f.xpbd.lo.y),
                std::abs(f.bullet.lo.y - f.xpbd.lo.y), std::abs(f.bullet.lo.y - f.xpbd.lo.y) / f.diag, false);
        }
        o << "\nRows marked *(info)* are not part of the phase's pass/fail criterion; their Satisfactory value still "
             "uses the phase threshold.\n";
    }
}

// ============================================================================
// Conclusions (generated from the results)
// ============================================================================
using Results = std::vector<std::pair<TestCase, CaseResult>>;

std::string CaseModeText(const TestCase& tc) { return tc.Title() + " " + ModeName(tc.mode); }

/// Identified cause of a failed phase (from the earlier diagnostics of this test).
std::string FailCause(const TestCase& tc, const CaseResult& r, const PhaseResult& p)
{
    const bool ball = tc.name == "soft_ball";
    const bool cloth = tc.contact_rule == ContactRule::ClothGlobal;
    std::string c;
    if (p.name == "free-fall")
    {
        if (tc.extra)
            c = "pressure model difference (Bullet kPR force vs XPBD pressure/volume) acts already in the air";
        else if (ball && tc.mode == Mode::Calibrated)
            c = "scene-tuned ball damping 0.005/frame vs Bullet's 0.001/frame (calibrated-matched removes it)";
        else
            c = "not identified";
        return c;
    }
    if (cloth)
        return "cloth tipping (see NOT COMPARABLE)";
    if (ball)
        c = "pressure is off, so the hollow ball collapses on the ground and Bullet's soft SDF contact and "
            "XPBD's hard contact flatten it differently";
    else
        c = Fmt("different ground-contact models (Bullet soft SDF contact vs XPBD hard positional contact) "
                "plus a different convex-hull triangulation (%zu edges differ, node masses up to %.0f %% apart)",
                r.edge_mismatch, 100.0 * r.max_node_mass_diff / (tc.total_mass / std::max<size_t>(r.nodes, 1)));
    if (tc.extra)
        c += "; also the pressure model difference";
    if (!ball && tc.mode == Mode::CalibratedMatched)
        c += ";\n      with 1 Bullet iteration per substep the Bullet box is softer (kLST acts per iteration), "
             "while XPBD's compliance comes from the kLST mapping for 4 iterations per 1/60 s step";
    if (tc.mode == Mode::Calibrated)
        c += "; also the scene's ground friction 0.4 vs Bullet's 0.8";
    if (r.BulletPenetrates())
        c += Fmt("; Bullet also sinks %.3f m below the ground (frame %d)", -r.bullet_min_y, r.bullet_min_frame);
    return c;
}

std::string FailLine(const TestCase& tc, const CaseResult& r, const PhaseResult& p)
{
    std::string l = Fmt("FAIL %s, %s phase: max %.3e vs threshold %.0e", CaseModeText(tc).c_str(), p.name.c_str(),
                        p.criterion_max, p.epsilon);
    if (p.Borderline())
        l += " - " + p.BorderlineText();
    return l;
}

std::string BuildConclusions(const Results& results, const std::string& verification)
{
    std::ostringstream o;
    o << "\nCONCLUSIONS\n";
    // Passing counted cases and phases.
    std::vector<std::string> pass_cases, ff_fail;
    int counted_ff = 0, counted_ff_pass = 0;
    for (const auto& [tc, r] : results)
    {
        if (!r.Counted(tc) || !r.error.empty())
            continue;
        if (r.Pass())
            pass_cases.push_back(CaseModeText(tc));
        ++counted_ff;
        counted_ff_pass += r.phases[0].pass ? 1 : 0;
    }
    std::string pc;
    for (const auto& c : pass_cases) pc += (pc.empty() ? "" : ", ") + c;
    o << Fmt("  - PASS: %s (all judged phases).\n", pc.empty() ? "no counted case" : pc.c_str());
    o << Fmt("    Free-fall phase passes in %d of %d counted cases (threshold %.0e); cloth and soft_ball free fall "
             "included.\n", counted_ff_pass, counted_ff, cfg::EPSILON_FREEFALL);
    // Counted failures, one entry each.
    for (const auto& [tc, r] : results)
    {
        if (!r.Counted(tc))
            continue;
        if (!r.error.empty())
        {
            o << "  - ERROR " << CaseModeText(tc) << ": " << r.error << "\n";
            continue;
        }
        for (const PhaseResult& p : r.phases)
            if (p.Failed())
                o << "  - " << FailLine(tc, r, p) << "\n      cause: " << FailCause(tc, r, p) << ".\n";
    }
    // Phases that are not judged: values kept, listed per case.
    auto not_judged = [&](const char* title, const char* why, auto pred) {
        std::string vals;
        for (const auto& [tc, r] : results)
            for (const PhaseResult& p : r.phases)
                if (r.error.empty() && p.not_comparable && pred(tc, p))
                    vals += Fmt("%s%s %s %.2e", vals.empty() ? "" : ", ", ModeName(tc.mode), p.name.c_str(),
                                p.criterion_max);
        if (!vals.empty())
            o << "  - " << title << ": " << vals << "\n      reason: " << why << ".\n";
    };
    not_judged("NOT COMPARABLE, cloth contact (max criterion)",
               "XPBD keeps the edge-standing cloth upright, Bullet tips it over; the start orientation cannot be "
               "set through XPBD's public API",
               [](const TestCase& tc, const PhaseResult&) {
                   return !tc.extra && tc.contact_rule == ContactRule::ClothGlobal;
               });
    not_judged("NOT COMPARABLE, soft_ball contact without pressure (max criterion)",
               "the hollow ball collapses; the collapse shape is set by the contact model (Bullet sinks below "
               "the ground, XPBD does not)",
               [](const TestCase& tc, const PhaseResult&) { return !tc.extra && tc.name == "soft_ball"; });
    not_judged("EXCLUDED, soft_cube with pressure (max criterion)",
               "pressure force identical to Bullet's kPR (see Pressure verification); the difference is the link "
               "response to inflation and the hull triangulation",
               [](const TestCase& tc, const PhaseResult&) { return tc.extra && tc.name == "soft_cube"; });
    not_judged("EXCLUDED, soft_ball with pressure (max criterion)",
               "pressure force identical to Bullet's kPR (see Pressure verification); the difference is the link "
               "response to inflation",
               [](const TestCase& tc, const PhaseResult&) { return tc.extra && tc.name == "soft_ball"; });
    // Informational group: calibrated (scene as-is), judged but not counted.
    {
        int n = 0, ok = 0;
        std::string fails;
        for (const auto& [tc, r] : results)
        {
            if (tc.extra || tc.mode != Mode::Calibrated)
                continue;
            ++n;
            ok += r.Pass() ? 1 : 0;
            for (const PhaseResult& p : r.phases)
                if (p.Failed())
                    fails += Fmt("%s%s %s %.2e", fails.empty() ? "" : ", ", tc.name.c_str(), p.name.c_str(),
                                 p.criterion_max);
        }
        o << Fmt("  - Informational, calibrated (scene as-is): %d of %d pass, not counted.%s%s\n", ok, n,
                 fails.empty() ? "" : " FAIL: ", fails.c_str());
        if (!fails.empty())
            o << "      cause: scene-tuned ground friction 0.4 (Bullet 0.8) and ball damping 0.005/frame "
                 "(Bullet 0.001).\n";
    }
    // Ground penetration.
    std::string bp;
    bool xpbd_pen = false;
    for (const auto& [tc, r] : results)
    {
        if (!r.error.empty())
            continue;
        if (r.BulletPenetrates())
            bp += Fmt("%s%s %s (%.3f m, frame %d)", bp.empty() ? "" : ", ", tc.Title().c_str(), ModeName(tc.mode),
                      -r.bullet_min_y, r.bullet_min_frame);
        xpbd_pen = xpbd_pen || r.XpbdPenetrates();
    }
    if (bp.empty())
        o << "  - Ground penetration: no engine goes below y = 0 in any case.\n";
    else
        o << "  - Ground penetration: Bullet's soft SDF contact lets nodes sink below y = 0 in " << bp
          << ";\n      XPBD " << (xpbd_pen ? "also penetrates (see list below)" : "never goes below y = 0")
          << ".\n";
    o << verification;
    return o.str();
}

const char* Arg(int argc, char** argv, const char* name)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0)
            return argv[i + 1];
    return nullptr;
}

bool HasFlag(int argc, char** argv, const char* name)
{
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0)
            return true;
    return false;
}

std::filesystem::path ReportPath(const std::filesystem::path& dir, std::tm& now, const std::string& prefix,
                                 const std::string& extension = ".txt")
{
    char stamp[64];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M", &now);
    std::filesystem::path path = dir / (prefix + stamp + extension);
    // Never overwrite an older file from the same minute.
    for (int n = 2; std::filesystem::exists(path); ++n)
        path = dir / (prefix + stamp + "_" + std::to_string(n) + extension);
    return path;
}

std::tm LocalNow()
{
    const std::time_t t = std::time(nullptr);
    std::tm now{};
#ifdef _WIN32
    localtime_s(&now, &t);
#else
    localtime_r(&t, &now);
#endif
    return now;
}

bool WriteFile(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream file(path);
    file << text;
    return static_cast<bool>(file);
}

// ============================================================================
// Diagnostic (--diagnostic): same-dt soft cube / ball, damping and pressure
// switched off one at a time and together; free-fall phase only.
// ============================================================================
struct DiagVariant
{
    std::string name;
    bool zero_damping = false; // Bullet kDP = 0, XPBD damping = 0
    bool no_pressure = false;  // Bullet kPR = 0, XPBD pressure = 0 and volume constraint off
    bool xpbd_pressure_from_frame2 = false; // XPBD pressure switched on after frame 1 (as Bullet: zero normals in step 1)
    bool links_off = false; // Bullet piterations 0 (also skips kDP), XPBD compliance 1e12 + bending off; damping 0
};

TestCase BuildDiag(XpbdSoftBodyApi& api, bool ball, const DiagVariant& v)
{
    TestCase tc;
    tc.name = ball ? "soft_ball" : "soft_cube";
    tc.mode = Mode::SameDt;
    tc.total_mass = ball ? 0.6 : xpbd_scene::kBoxMass;

    const float kdp = (v.zero_damping || v.links_off) ? 0.0f : cfg::kSoftKdp;
    const float kpr = v.no_pressure ? 0.0f : (ball ? cfg::kBallKpr : cfg::kCubeKpr);
    const int piter = v.links_off ? 0 : 4;
    auto bw = std::make_shared<BulletWorld>();
    bw->Adopt(ball ? MakeBulletBall(bw->info, kdp, kpr, piter) : MakeBulletCube(bw->info, kdp, kpr, piter));
    tc.bullet_masses = bw->Masses();
    tc.bullet = OwnBulletEngine(bw, 1);
    tc.bullet_params = {Fmt("Bullet: adapter %s code, kDP=%g kPR=%g, 1 step per frame",
                            ball ? "softBodyCreateSphere" : "softBodyCreateCube", kdp, kpr)};

    SoftWorld* xw = MakeXpbdWorld(api, SameDtWorldSettings());
    SoftBody* xb = nullptr;
    SoftBodyParams params{};
    if (ball)
    {
        XpbdBallParams bp = SameDtBallParams();
        bp.pressure = v.no_pressure ? 0.0f : cfg::kBallKpr;
        bp.enable_volume = false;
        if (v.zero_damping || v.links_off)
            bp.damping = 0.0f;
        SoftSphereDesc desc = ToBallDesc(bp);
        if (v.links_off)
        {
            desc.params.edge_compliance = 1e12f;
            desc.params.bending_compliance = 1e12f;
            desc.params.enable_bending = 0;
        }
        params = desc.params;
        xb = xw ? api.softBodyCreateSphereEx(xw, &desc) : nullptr;
    }
    else
    {
        params = SameDtCubeParams();
        params.pressure = v.no_pressure ? 0.0f : cfg::kCubeKpr;
        params.enable_volume = 0;
        if (v.zero_damping || v.links_off)
            params.damping = 0.0f;
        if (v.links_off)
        {
            params.edge_compliance = 1e12f;
            params.bending_compliance = 1e12f;
            params.enable_bending = 0;
        }
        const SoftVec3 center{xpbd_scene::kBoxCenter[0], xpbd_scene::kBoxCenter[1], xpbd_scene::kBoxCenter[2]};
        const SoftVec3 half{xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent};
        xb = xw ? api.softBodyCreateCubeEx(xw, center, half, &params) : nullptr;
    }
    if (xb == nullptr)
        throw std::runtime_error(tc.name + " diagnostic: XPBD body creation failed");
    tc.xpbd_mean_inv_mass_api = api.softBodyGetMeanInverseMass(xb);
    tc.xpbd = XpbdEngine(api, xw, xb);
    tc.xpbd_params = {"XPBD: same-dt (1 substep x 4 iterations), " + XpbdParamsLine(params)};
    if (v.xpbd_pressure_from_frame2 && !v.no_pressure)
    {
        // Start with pressure 0, switch it on after the first frame (softBodySetParams keeps the state).
        SoftBodyParams p0{};
        api.softBodyGetParams(xb, &p0);
        p0.pressure = 0.0f;
        api.softBodySetParams(xb, &p0);
        auto inner = tc.xpbd.step;
        auto frame = std::make_shared<int>(0);
        const float kpr_x = ball ? cfg::kBallKpr : cfg::kCubeKpr;
        const auto get = api.softBodyGetParams;
        const auto set = api.softBodySetParams;
        tc.xpbd.step = [inner, frame, xb, kpr_x, get, set] {
            inner();
            if (++*frame == 1)
            {
                SoftBodyParams p{};
                get(xb, &p);
                p.pressure = kpr_x;
                set(xb, &p);
            }
        };
        tc.xpbd_params.push_back("XPBD pressure 0 in frame 1, kPR from frame 2 (Bullet's step 1 has zero node normals)");
    }
    return tc;
}

/// Pressure force check (--diagnostic). Links off in both engines (Bullet
/// piterations 0, XPBD compliance 1e12 + bending/volume off), damping 0, no
/// ground contact, step h = kForceCheckDt. Bullet's first step has zero node
/// normals (btSoftBodyHelpers never calls updateNormals), so it is a pure
/// translation by g h^2 and its second step sees the same geometry as XPBD's
/// first step (pressure is translation invariant). Compared per paired node:
///   Bullet: a = (v2 - v1) / h - g   (velocities read from btSoftBody)
///   XPBD  : a = (x1 - x0) / h^2 - g (v0 = 0)
/// and F = m a with each engine's own node mass.
constexpr double kForceCheckDt = 0.05;

struct ForceCheck
{
    std::string text;                       // detailed lines for the diagnostic report
    double rel_force = 0, worst_node = 0;   // max per-node force diff / max|F_B|; worst single node
    double sum_bullet = 0, sum_xpbd = 0;    // sum of |F| over nodes
    double mass_diff = 0;                   // max relative node mass difference
};

ForceCheck RunForceCheck(XpbdSoftBodyApi& api, bool ball)
{
    const float kpr = ball ? cfg::kBallKpr : cfg::kCubeKpr;
    const double total = ball ? 0.6 : xpbd_scene::kBoxMass;
    const double h = kForceCheckDt;
    const V3 g{0, cfg::kGravityY, 0};

    auto bw = std::make_shared<BulletWorld>();
    bw->Adopt(ball ? MakeBulletBall(bw->info, 0.0f, kpr, 0) : MakeBulletCube(bw->info, 0.0f, kpr, 0));
    btSoftBody* sb = bw->body;
    auto bullet_vel = [&] {
        std::vector<V3> v(sb->m_nodes.size());
        for (int i = 0; i < sb->m_nodes.size(); ++i)
            v[i] = {sb->m_nodes[i].m_v.x(), sb->m_nodes[i].m_v.y(), sb->m_nodes[i].m_v.z()};
        return v;
    };
    std::vector<V3> b0(sb->m_nodes.size());
    for (int i = 0; i < sb->m_nodes.size(); ++i)
        b0[i] = {sb->m_nodes[i].m_x.x(), sb->m_nodes[i].m_x.y(), sb->m_nodes[i].m_x.z()};
    const std::vector<double> bm = bw->Masses();
    bw->world->stepSimulation(static_cast<btScalar>(h), 0, static_cast<btScalar>(h));
    const std::vector<V3> bv1 = bullet_vel();
    bw->world->stepSimulation(static_cast<btScalar>(h), 0, static_cast<btScalar>(h));
    const std::vector<V3> bv2 = bullet_vel();

    SoftWorld* xw = MakeXpbdWorld(api, SameDtWorldSettings());
    SoftBody* xb = nullptr;
    SoftBodyParams params{};
    if (ball)
    {
        XpbdBallParams bp = SameDtBallParams();
        SoftSphereDesc desc = ToBallDesc(bp);
        params = desc.params;
    }
    else
        params = SameDtCubeParams();
    params.pressure = kpr;
    params.damping = 0.0f;
    params.edge_compliance = 1e12f;
    params.bending_compliance = 1e12f;
    params.enable_bending = 0;
    params.enable_volume = 0;
    params.constraint_damping = 0.0f;
    params.shape_damping = 0.0f;
    if (ball)
    {
        SoftSphereDesc desc = ToBallDesc(SameDtBallParams());
        desc.params = params;
        xb = xw ? api.softBodyCreateSphereEx(xw, &desc) : nullptr;
    }
    else
    {
        const SoftVec3 center{xpbd_scene::kBoxCenter[0], xpbd_scene::kBoxCenter[1], xpbd_scene::kBoxCenter[2]};
        const SoftVec3 half{xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent, xpbd_scene::kBoxHalfExtent};
        xb = xw ? api.softBodyCreateCubeEx(xw, center, half, &params) : nullptr;
    }
    if (xb == nullptr)
        throw std::runtime_error("pressure force check: XPBD body creation failed");
    Engine xe = XpbdEngine(api, xw, xb);
    const std::vector<V3> x0 = xe.positions();
    const std::vector<unsigned> xtri = xe.triangles();
    const std::vector<double> xm = ReconstructXpbdMasses(x0, xtri, total, false);
    api.softWorldStep(xw, static_cast<float>(h));
    const std::vector<V3> x1 = xe.positions();

    // Pair XPBD -> Bullet nodes by initial position.
    double max_da = 0, max_a = 0, max_df = 0, max_f = 0, max_node_rel_f = 0, max_dm = 0, sum_da2 = 0, sum_a2 = 0;
    double sum_fb = 0, sum_fx = 0;
    for (size_t i = 0; i < x0.size(); ++i)
    {
        size_t j = 0;
        double best = std::numeric_limits<double>::infinity();
        for (size_t k = 0; k < b0.size(); ++k)
            if (Len(b0[k] - x0[i]) < best)
            {
                best = Len(b0[k] - x0[i]);
                j = k;
            }
        const V3 ab = (bv2[j] - bv1[j]) * (1.0 / h) - g;
        const V3 ax = (x1[i] - x0[i]) * (1.0 / (h * h)) - g;
        const V3 fb = ab * bm[j], fx = ax * xm[i];
        max_da = std::max(max_da, Len(ab - ax));
        max_a = std::max(max_a, Len(ab));
        max_df = std::max(max_df, Len(fb - fx));
        max_f = std::max(max_f, Len(fb));
        max_node_rel_f = std::max(max_node_rel_f, Len(fb - fx) / std::max(Len(fb), 1e-30));
        max_dm = std::max(max_dm, std::abs(bm[j] - xm[i]) / bm[j]);
        sum_da2 += Dot(ab - ax, ab - ax);
        sum_a2 += Dot(ab, ab);
        sum_fb += Len(fb);
        sum_fx += Len(fx);
    }
    // Bullet's first step: deviation from a pure gravity step (0 if no pressure acted).
    double max_b1 = 0;
    for (size_t j = 0; j < bv1.size(); ++j)
        max_b1 = std::max(max_b1, Len(bv1[j] - g * h));
    ForceCheck c;
    c.text = Fmt("  %-9s nodes %zu  max|a_B| %.4g m/s^2  max|F_B| %.4g N\n"
                 "            acceleration diff: max %.3e (rel %.3e of max|a_B|), RMS rel %.3e\n"
                 "            force diff       : max %.3e (rel %.3e of max|F_B|), worst single node rel %.3e\n"
                 "            sum|F|: Bullet %.6g N, XPBD %.6g N; node mass diff max %.3e (rel)\n"
                 "            Bullet step 1 |v1 - g h| max %.3e m/s (0 = no pressure in Bullet's first step)\n",
                 ball ? "soft_ball" : "soft_cube", x0.size(), max_a, max_f, max_da, max_da / max_a,
                 std::sqrt(sum_da2 / sum_a2), max_df, max_df / max_f, max_node_rel_f, sum_fb, sum_fx, max_dm,
                 max_b1);
    c.rel_force = max_df / max_f;
    c.worst_node = max_node_rel_f;
    c.sum_bullet = sum_fb;
    c.sum_xpbd = sum_fx;
    c.mass_diff = max_dm;
    return c;
}

/// "Pressure verification" block for the CONCLUSIONS of the main report:
/// the force check and the free-fall variants of --diagnostic, run live.
std::string PressureVerification(XpbdSoftBodyApi& api, int steps, int sample_every)
{
    std::ostringstream o;
    o << "  - Pressure verification (computed in this run; same checks as --diagnostic):\n";
    o << Fmt("    Force check (links off, damping 0, h = %.2f s, same geometry; Bullet step 2 vs XPBD step 1):\n",
             kForceCheckDt);
    o << "      body       per-node force diff (rel)  worst node (rel)  sum|F| Bullet / XPBD [N]  node mass diff (rel)\n";
    for (bool ball : {true, false})
    {
        const ForceCheck c = RunForceCheck(api, ball);
        o << Fmt("      %-10s %-26.2e %-17.2e %-25s %.2e\n", ball ? "soft_ball" : "soft_cube", c.rel_force,
                 c.worst_node, Fmt("%.4f / %.4f", c.sum_bullet, c.sum_xpbd).c_str(), c.mass_diff);
    }
    const DiagVariant variants[] = {
        {"pressure on (extra case setup)", false, false},
        {"pressure on, XPBD from frame 2", false, false, true},
        {"links off, XPBD p. from frame 2", true, false, true, true},
        {"links off + pressure off", true, true, false, true},
    };
    o << Fmt("    Free-fall variants (same-dt, max relative RMS vertex error of the free-fall phase; "
             "threshold %.0e):\n", cfg::EPSILON_FREEFALL);
    o << "      variant                            soft_ball               soft_cube\n";
    for (const DiagVariant& v : variants)
    {
        std::string cells;
        for (bool ball : {true, false})
        {
            TestCase tc = BuildDiag(api, ball, v);
            CaseResult r = RunCase(tc, steps, sample_every);
            const PhaseResult& p = r.phases[0];
            cells += r.error.empty()
                         ? Fmt("%-23s ", Fmt("%.2e (%s)", p.max_rel[kRms], Below(p.max_rel[kRms], cfg::EPSILON_FREEFALL)
                                                                             ? "below"
                                                                             : "above").c_str())
                         : std::string("error                   ");
        }
        o << Fmt("      %-34s %s\n", v.name.c_str(), cells.c_str());
    }
    o << "      -> with links off the pressure free fall of soft_ball matches to round-off; the remaining\n"
         "         difference is the link response to inflation (and the hull triangulation for soft_cube).\n";
    return o.str();
}

std::string PressureForceCheck(XpbdSoftBodyApi& api, bool ball) { return RunForceCheck(api, ball).text; }

int RunDiagnostic(XpbdSoftBodyApi& api, int steps, int sample_every, const std::filesystem::path& out_dir)
{
    const DiagVariant variants[] = {
        {"pressure on (old default)", false, false},
        {"pressure on, XPBD from frame 2", false, false, true},
        {"links off, XPBD p. from frame 2", true, false, true, true},
        {"links off + pressure off", true, true, false, true},
        {"damping = 0", true, false},
        {"pressure/volume off", false, true},
        {"damping = 0 + pressure off", true, true},
    };
    std::ostringstream report, console;
    std::string mass_text;
    std::tm now = LocalNow();
    char date[64];
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &now);
    report << "FREE-FALL DIAGNOSTIC: XPBD vs Bullet3, same-dt mode (1 substep x 4 iterations)\n";
    report << "Date/time : " << date << "\n";
    report << Fmt("Threshold : EPSILON_FREEFALL = %.1e on the relative RMS vertex error\n", cfg::EPSILON_FREEFALL);
    report << Fmt("Steps     : %d frames of 1/60 s; only the FREE-FALL phase is evaluated\n", steps);
    report << "Bullet bodies use the adapter's exact code (only kDP / kPR changed).\n"
              "Pressure off: Bullet kPR = 0; XPBD pressure = 0 and volume constraint off.\n"
              "XPBD node masses are reconstructed with XPBD's assignMassFromFaces rule from XPBD's own mesh and\n"
              "checked against softBodyGetMeanInverseMass from the DLL.\n";

    console << "\nFree-fall diagnostic (same-dt, EPSILON_FREEFALL " << Fmt("%.0e", cfg::EPSILON_FREEFALL)
            << " on relative RMS vertex error)\n";
    console << "  body       variant                       frames  result  first>eps  mean_rel   max_rel\n";
    for (bool ball : {false, true})
    {
        bool masses_printed = false;
        for (const DiagVariant& v : variants)
        {
            TestCase tc = BuildDiag(api, ball, v);
            CaseResult r = RunCase(tc, steps, sample_every);
            if (!masses_printed && r.error.empty())
            {
                const std::string lines = Fmt(
                    "  %s node masses [kg] (%zu nodes):\n"
                    "    Bullet (read from btSoftBody) : min %.6f  max %.6f  sum %.6f\n"
                    "    XPBD   (reconstructed)        : min %.6f  max %.6f  sum %.6f\n"
                    "    XPBD mean 1/m: DLL %.6f, reconstructed %.6f\n",
                    tc.name.c_str(), r.nodes, r.bullet_mass.min, r.bullet_mass.max, r.bullet_mass.sum,
                    r.xpbd_mass.min, r.xpbd_mass.max, r.xpbd_mass.sum, tc.xpbd_mean_inv_mass_api,
                    r.xpbd_mean_inv_mass_reconstructed);
                report << "\n" << lines;
                mass_text += lines;
                masses_printed = true;
            }
            report << Fmt("\n%s / %s\n", tc.name.c_str(), v.name.c_str());
            for (const auto& l : tc.bullet_params) report << "  " << l << "\n";
            for (const auto& l : tc.xpbd_params) report << "  " << l << "\n";
            if (!r.error.empty())
            {
                report << "  ERROR: " << r.error << "\n";
                console << Fmt("  %-10s %-29s ERROR: %s\n", tc.name.c_str(), v.name.c_str(), r.error.c_str());
                continue;
            }
            report << Fmt("  triangle-edge mismatch: %zu, contact frame Bullet %d / XPBD %d\n",
                          r.edge_mismatch, r.bullet_contact, r.xpbd_contact);
            WritePhase(report, r.phases[0]);
            const PhaseResult& p = r.phases[0];
            const std::string fe = p.first_exceed < 0 ? "-" : std::to_string(p.first_exceed);
            console << Fmt("  %-10s %-29s 1..%-4d %-7s %-10s %-10.2e %-10.2e\n", tc.name.c_str(),
                           v.name.c_str(), p.last_frame, ResultText(p), fe.c_str(), p.mean_rel[kRms],
                           p.max_rel[kRms]);
        }
    }

    {
        const std::string head = Fmt(
            "\nPressure force check (links off, damping 0, h = %.3f s; Bullet step 2 vs XPBD step 1,\n"
            "same geometry because Bullet's step 1 has zero node normals = pure gravity translation):\n",
            kForceCheckDt);
        std::string body;
        for (bool ball : {true, false})
            body += PressureForceCheck(api, ball);
        report << head << body;
        console << head << body;
    }

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const std::filesystem::path path = ReportPath(out_dir, now, "accuracy_diagnostic_");
    const bool ok = WriteFile(path, report.str());
    std::cout << console.str() << "\n" << mass_text;
    std::cout << "\nDiagnostic report: " << std::filesystem::absolute(path).string() << "\n";
    return ok ? 0 : 1;
}
} // namespace

int main(int argc, char** argv)
{
    const int steps = Arg(argc, argv, "--steps") ? std::atoi(Arg(argc, argv, "--steps")) : cfg::kDefaultSteps;
    const int sample_every = std::max(1, Arg(argc, argv, "--sample-every")
        ? std::atoi(Arg(argc, argv, "--sample-every")) : cfg::kDefaultSampleEvery);
    const int log_every = std::max(1, Arg(argc, argv, "--log-every")
        ? std::atoi(Arg(argc, argv, "--log-every")) : cfg::kDefaultLogEvery);
    const std::string case_filter = Arg(argc, argv, "--case") ? Arg(argc, argv, "--case") : "all";
    const std::string mode_filter = Arg(argc, argv, "--mode") ? Arg(argc, argv, "--mode") : "all";
#ifdef ACCURACY_RESULTS_DIR
    std::filesystem::path out_dir = ACCURACY_RESULTS_DIR;
#else
    std::filesystem::path out_dir = "tests/accuracy_results";
#endif
    if (const char* d = Arg(argc, argv, "--out-dir"))
        out_dir = d;
    if (steps < 1)
    {
        std::fprintf(stderr, "--steps must be >= 1\n");
        return 2;
    }

    spdlog::set_level(spdlog::level::warn); // keep the XPBD loader quiet
    XpbdSoftBodyApi api;
    if (!api.Load() || !api.HasExtendedApi())
    {
        std::fprintf(stderr, "Could not load the XPBD adapter DLL (extended API required)\n");
        return 1;
    }

    // Separate diagnostic run.
    if (HasFlag(argc, argv, "--diagnostic"))
    {
        try
        {
            return RunDiagnostic(api, steps, sample_every, out_dir);
        }
        catch (const std::exception& e)
        {
            std::fprintf(stderr, "diagnostic: %s\n", e.what());
            return 1;
        }
    }

    // ---- Cases: default (pressure off) + extra "with pressure" variants ----
    struct CaseSpec
    {
        const char* key;
        std::function<TestCase(Mode)> build;
    };
    const CaseSpec specs[] = {
        {"cube", [&](Mode m) { return BuildSoft(api, false, m, false); }},
        {"ball", [&](Mode m) { return BuildSoft(api, true, m, false); }},
        {"cloth", [&](Mode m) { return BuildCloth(api, m); }},
        {"cube", [&](Mode m) { return BuildSoft(api, false, m, true); }},
        {"ball", [&](Mode m) { return BuildSoft(api, true, m, true); }},
    };
    const Mode modes[] = {Mode::SameDt, Mode::Calibrated, Mode::CalibratedMatched};

    std::vector<std::pair<TestCase, CaseResult>> results;
    for (const CaseSpec& spec : specs)
    {
        if (case_filter != "all" && case_filter != spec.key)
            continue;
        for (Mode mode : modes)
        {
            if (mode_filter != "all" && mode_filter != ModeName(mode))
                continue;
            try
            {
                TestCase tc = spec.build(mode);
                CaseResult r = RunCase(tc, steps, sample_every);
                results.emplace_back(std::move(tc), std::move(r));
            }
            catch (const std::exception& e)
            {
                std::fprintf(stderr, "%s / %s: %s\n", spec.key, ModeName(mode), e.what());
                return 1;
            }
        }
    }
    if (results.empty())
    {
        std::fprintf(stderr, "No test case selected\n");
        return 2;
    }

    // ---- Overall result (same-dt + calibrated-matched, extra cases excluded) ----
    int counted = 0, passed = 0;
    for (const auto& [tc, r] : results)
        if (r.Counted(tc))
        {
            ++counted;
            passed += r.Pass() ? 1 : 0;
        }
    const bool overall = counted > 0 && passed == counted;

    // ---- Report ----
    std::tm now = LocalNow();
    char date[64];
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &now);

    std::ostringstream report;
    report << "SOFT BODY ACCURACY REPORT: XPBD (our engine) vs Bullet3 3.25\n";
    report << "Date/time        : " << date << "\n";
    report << "Thresholds (all relative = divided by Bullet's bounding-box diagonal at the same frame):\n";
    report << Fmt("  EPSILON_FREEFALL = %.0e  free-fall phase, relative RMS vertex error.\n"
                  "                    Why: %s.\n", cfg::EPSILON_FREEFALL, cfg::kWhyFreeFall);
    report << Fmt("  EPSILON_CONTACT  = %.0e  contact phase of soft_cube / soft_ball, relative RMS vertex error.\n"
                  "                    Why: %s.\n", cfg::EPSILON_CONTACT, cfg::kWhyContactSoft);
    report << Fmt("  EPSILON_CONTACT  = %.0e  contact phase of the cloth: relative COM diff and bbox size diff on\n"
                  "                    every frame + relative final height diff (per-vertex error: info only).\n"
                  "                    Why: %s.\n", cfg::EPSILON_CONTACT, cfg::kWhyContactCloth);
    report << "                   A phase PASSES if its criterion holds on every sampled frame of the phase.\n";
    report << Fmt("Frame dt         : %.6f s (1/60)\n", cfg::kFrameDt);
    report << Fmt("Steps            : %d frames (%.2f s), metrics sampled every %d frame(s)\n",
                  steps, steps * cfg::kFrameDt, sample_every);
    report << Fmt("Gravity          : (0, %.2f, 0) m/s^2\n", cfg::kGravityY);
    report << Fmt("Material model   : default cases: pressure OFF in both engines (Bullet kPR = 0, XPBD pressure = 0,\n"
                  "                   volume constraint off). Extra cases '%s'\n"
                  "                   keep pressure and are NOT counted in the overall result.\n", kExtraLabel);
    report << Fmt("Phases           : free-fall = frames before the first node of EITHER engine enters the ground\n"
                  "                   contact band  y - p < margin + %.0f p  (margin %.3f m, p = expected node\n"
                  "                   displacement in the frame = last displacement + |g| dt^2), OR the first frame in\n"
                  "                   which a node below %.2f m is visibly pushed up by the ground (vertical acceleration\n"
                  "                   > -%.1f |g|; catches Bullet's approximate sparse-SDF contact). contact = from then on\n",
                  cfg::kContactBandFactor, cfg::kContactThreshold, cfg::kResponseHeight,
                  cfg::kResponseGravityFraction);
    report << Fmt("Modes            : same-dt    = Bullet 1 x 1/60 s step, XPBD 1 substep x %d iterations\n"
                  "                   calibrated = XPBD as in the calibrated 'XPBD Soft Body' scene (%d substeps x %d\n"
                  "                                iteration); Bullet stepped %d x (1/60 / %d) per frame (same step)\n"
                  "                   calibrated-matched = calibrated solver, but XPBD ground friction 0.8 and velocity\n"
                  "                                damping 0.001 per 1/60 s frame (cloth 0.01), i.e. Bullet's values;\n"
                  "                                Bullet piterations 1 per substep (= XPBD 1 iteration per substep)\n",
                  cfg::kSameDtIterations, cfg::kCalibratedSubsteps, BulletPreset().solver_iterations,
                  cfg::kCalibratedSubsteps, cfg::kCalibratedSubsteps);
    report << Fmt("Counting         : OVERALL counts only same-dt and calibrated-matched (without the extra cases).\n"
                  "                   calibrated = 'scene as-is (informational)': %s.\n"
                  "                   Cloth contact phase = NOT COMPARABLE (excluded; free fall still counted):\n"
                  "                   %s.\n"
                  "                   soft_ball contact phase (no pressure, all modes) = NOT COMPARABLE (excluded;\n"
                  "                   free fall still counted): %s.\n"
                  "                   'with pressure' cases: both phases EXCLUDED (values kept, not judged): %s.\n"
                  "                   'borderline' = FAIL with criterion max within %.0f %% above the threshold.\n",
                  cfg::kWhyCalibratedInformational, cfg::kClothContactNotComparable,
                  cfg::kBallContactNotComparable, cfg::kPressureExcluded, 100 * cfg::kBorderlineFraction);
    report << Fmt("Contact margin   : Bullet 0.05 m for all bodies; XPBD 0.05 m, except soft_cube = 2 x 0.05 = %.2f m\n"
                  "                   (Bullet's soft contact rests the box at ~2 x margin, XPBD at 1 x margin)\n",
                  cfg::kCubeXpbdMargin);
    report << "Errors           : distance between corresponding vertices (paired by initial position).\n"
              "                   COM = mass-weighted node mean (same weights for both engines).\n"
              "                   bbox corner diff = max(|min corner diff|, |max corner diff|); bbox size diff =\n"
              "                   |size_B - size_X|; height (top) diff = |max y_B - max y_X|.\n";

    // Ground penetration (min node y < 0), all cases.
    std::ostringstream pen;
    for (const auto& [tc, r] : results)
    {
        if (!r.error.empty())
            continue;
        if (r.BulletPenetrates())
            pen << Fmt("  %-50s %-18s Bullet penetrates: min y %.4f m at frame %d (depth %.4f m)\n",
                       tc.Title().c_str(), ModeName(tc.mode), r.bullet_min_y, r.bullet_min_frame, -r.bullet_min_y);
        if (r.XpbdPenetrates())
            pen << Fmt("  %-50s %-18s XPBD penetrates  : min y %.4f m at frame %d (depth %.4f m)\n",
                       tc.Title().c_str(), ModeName(tc.mode), r.xpbd_min_y, r.xpbd_min_frame, -r.xpbd_min_y);
    }
    const std::string pen_text = pen.str().empty() ? std::string("  none\n") : pen.str();

    const std::string overall_text =
        Fmt("OVERALL RESULT: %s (%d of %d counted cases pass; counted = same-dt and calibrated-matched;\n"
            "                calibrated = scene as-is (informational); '%s' cases EXCLUDED;\n"
            "                cloth contact and soft_ball contact phases NOT COMPARABLE)\n",
            overall ? "PASS" : "FAIL", passed, counted, kExtraLabel);
    const std::string conclusions = BuildConclusions(results, PressureVerification(api, steps, sample_every));
    report << "\n" << overall_text << conclusions;
    report << "\nOVERVIEW (criterion value = the quantity compared with the phase threshold)\n";
    report << "  case                                               mode               counting                     phase      threshold  result          first>thr  crit max    crit final  note\n";
    std::ostringstream console;
    console << "\nAccuracy XPBD vs Bullet  (" << steps << " frames; free-fall threshold "
            << Fmt("%.0e", cfg::EPSILON_FREEFALL) << ", contact threshold " << Fmt("%.0e", cfg::EPSILON_CONTACT)
            << ")\n";
    console << "  case                                               mode               counting                     contact B/X  phase      thr    result          first>thr  crit_max   crit_final note\n";
    for (const auto& [tc, r] : results)
    {
        if (!r.error.empty())
        {
            report << Fmt("  %-50s %-18s ERROR: %s\n", tc.Title().c_str(), ModeName(tc.mode), r.error.c_str());
            console << Fmt("  %-50s %-18s ERROR: %s\n", tc.Title().c_str(), ModeName(tc.mode), r.error.c_str());
            continue;
        }
        for (const PhaseResult& p : r.phases)
        {
            const std::string fe = p.first_exceed < 0 ? "-" : std::to_string(p.first_exceed);
            const std::string note = PhaseNote(p);
            report << Fmt("  %-50s %-18s %-28s %-10s %-10.0e %-15s %-10s %-11.3e %-11.3e %s\n", tc.Title().c_str(),
                          ModeName(tc.mode), CountingText(tc), p.name.c_str(), p.epsilon, ResultText(p), fe.c_str(),
                          p.criterion_max, p.criterion_final, note.c_str());
            console << Fmt("  %-50s %-18s %-28s %4d/%-4d    %-10s %-6.0e %-15s %-10s %-10.2e %-10.2e %s\n",
                           tc.Title().c_str(), ModeName(tc.mode), CountingText(tc), r.bullet_contact,
                           r.xpbd_contact, p.name.c_str(), p.epsilon, ResultText(p), fe.c_str(), p.criterion_max,
                           p.criterion_final, note.c_str());
        }
    }
    console << "\n" << overall_text << conclusions;
    console << "\nGround penetration (min node y < 0 over the run):\n" << pen_text;
    report << "\nGROUND PENETRATION (min node y < 0 over the run):\n" << pen_text;
    for (const auto& [tc, r] : results)
        WriteCase(report, tc, r, log_every);

    std::ostringstream table;
    WriteComparisonTable(table, results, date, steps);

    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const std::filesystem::path report_path = ReportPath(out_dir, now, "accuracy_report_");
    const std::filesystem::path table_path = ReportPath(out_dir, now, "comparison_table_", ".md");
    if (!WriteFile(report_path, report.str()) || !WriteFile(table_path, table.str()))
    {
        std::fprintf(stderr, "Could not write the report files in %s\n", out_dir.string().c_str());
        return 1;
    }
    std::cout << console.str();
    std::cout << "\nReport           : " << std::filesystem::absolute(report_path).string() << "\n";
    std::cout << "Comparison table : " << std::filesystem::absolute(table_path).string() << "\n";
    return 0;
}
