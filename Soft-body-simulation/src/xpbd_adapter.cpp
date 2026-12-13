
#include "physics/SoftBodyAdapter.h"
#include "soft_body/xpbd_solver.hpp"
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
#include "benchmark_phase_timings.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

// XPBD soft-body adapter that mirrors the Bullet adapter API.
//
// One softWorldStep(dt) call runs `substeps` XPBD substeps of h = dt / substeps:
//   1. external forces (gravity, Bullet-style pressure) and position prediction
//   2. contact generation (ground plane y = 0, soft-soft node/face) with margins
//   3. `iterations` passes: contacts first, then edge/bending links, then volume
//      (same order as Bullet's Positions solver preset)
//   4. v = (x - x_prev) / h, velocity-level friction and restitution (Mueller et al.)
//   5. optional rigid-mode shape damping, then global damping v *= (1 - kDP) once
//      per substep. Links and volume can also carry XPBD constraint damping.

using soft_body::Vec3;

namespace {

constexpr double kBulletFrameDt = 1.0 / 60.0;

struct GroundContact {
    std::size_t particle = 0;
    double lambda = 0.0;
    double normal_velocity_before = 0.0;
};

struct SoftContact {
    SoftBody* node_body = nullptr;
    SoftBody* face_body = nullptr;
    std::size_t node = 0;
    std::array<std::size_t, 3> face{};
    std::array<double, 3> weights{};
    Vec3 normal{};
    double margin = 0.0;
    double friction = 0.0;
    double restitution = 0.0;
    double compliance = 0.0;
    double lambda = 0.0;
    double normal_velocity_before = 0.0;
};

struct BodyBounds { Vec3 min, max; };

SoftBodyParams defaultParams() {
    SoftBodyParams p{};
    p.total_mass = 1.0f;
    p.edge_compliance = 1e-5f;
    p.bending_compliance = 1e-5f;
    p.volume_compliance = 0.0f;
    p.pressure = 0.0f;
    p.damping = 0.0f;
    p.friction = 0.6f;
    p.restitution = 0.0f;
    p.contact_margin = 0.02f;
    p.contact_compliance = 0.0f;
    p.solver_iterations = 10;
    p.enable_bending = 1;
    p.enable_volume = 0;
    p.constraint_damping = 0.0f;
    p.shape_damping = 0.0f;
    p.volume_rest_scale = 1.0f;
    return p;
}

bool validParams(const SoftBodyParams& p) {
    const float values[] = {
        p.total_mass, p.edge_compliance, p.bending_compliance, p.volume_compliance,
        p.pressure, p.damping, p.friction, p.restitution, p.contact_margin,
        p.contact_compliance, p.constraint_damping, p.shape_damping, p.volume_rest_scale
    };
    for (const float v : values) {
        if (!std::isfinite(v))
            return false;
    }
    return p.total_mass > 0.0f &&
           p.edge_compliance >= 0.0f &&
           p.bending_compliance >= 0.0f &&
           p.volume_compliance >= 0.0f &&
           p.pressure >= 0.0f &&
           p.damping >= 0.0f && p.damping < 1.0f &&
           p.friction >= 0.0f && p.friction <= 2.0f &&
           p.restitution >= 0.0f && p.restitution <= 1.0f &&
           p.contact_margin >= 0.0f && p.contact_margin <= 1.0f &&
           p.contact_compliance >= 0.0f &&
           p.constraint_damping >= 0.0f &&
           p.shape_damping >= 0.0f && p.shape_damping <= 1.0f &&
           p.volume_rest_scale > 0.0f && p.volume_rest_scale <= 4.0f &&
           p.solver_iterations >= 1 && p.solver_iterations <= 64;
}

// XPBD compliance that removes the same fraction of an isolated link's error per
// 1/60 s frame as Bullet's PSolve_Links with material stiffness kLST and
// `iterations` position iterations: beta = 1 - (1 - kLST)^iterations,
// compliance = dt^2 * w * (1 - beta) / beta.
double bulletLinkCompliance(double klst, int iterations, double w) {
    const double beta = 1.0 - std::pow(1.0 - klst, iterations);
    if (beta <= 0.0)
        return 1.0;
    return kBulletFrameDt * kBulletFrameDt * w * (1.0 - beta) / beta;
}

} // namespace

struct SoftWorld {
    Vec3 gravity{0.0, -9.81, 0.0};
    SoftWorldSettings settings{1, 1.0f};

    std::vector<SoftBody*> bodies;
    std::vector<SoftRigidBody*> rigid_bodies;

    std::vector<SoftContact> soft_contacts;
    std::vector<BodyBounds> soft_contact_bounds;
    SoftWorldStats stats{};

    std::size_t sphere_mesh_contact_count = 0;
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    soft_body::benchmark::PhaseTimings benchmark_phase_timings{};
    bool benchmark_phase_timing_enabled = false;
#endif
};

struct SoftBody {
    SoftWorld* world = nullptr;

    soft_body::XPBDSolver solver;
    std::vector<unsigned int> triangle_indices;

    SoftBodyParams params = defaultParams();
    // Constraint indices identifying mesh edges; other links are bending links.
    std::size_t edge_constraint_count = 0;
    std::vector<std::size_t> edge_constraint_indices;
    std::vector<std::uint8_t> edge_constraint_mask;
    bool is_configurable_sphere = false;
    bool is_closed = false;

    // Bullet node area (mean of |2A| over adjacent faces, rest state) for pressure.
    std::vector<double> rest_node_area;
    double rest_volume = 0.0;

    std::vector<Vec3> normal_scratch;
    std::vector<GroundContact> ground_contacts;
};

struct SoftRigidBody {
    SoftWorld* world = nullptr;

    Vec3 position{};
    Vec3 previous_position{};
    Vec3 velocity{};

    double radius = 0.5;
    double mass = 1.0;
};

namespace {

SoftVec3 fromXPBD(const Vec3& value) {
    return {
        static_cast<float>(value.x),
        static_cast<float>(value.y),
        static_cast<float>(value.z)
    };
}

Vec3 toXPBD(SoftVec3 value) {
    return {value.x, value.y, value.z};
}

// ---------------------------------------------------------------------------
// Geometry helpers
// ---------------------------------------------------------------------------

Vec3 closestPointOnTriangle(
    const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c,
    double& wa, double& wb, double& wc) {
    const auto ab = b - a, ac = c - a, ap = p - a;
    const double d1 = ab.dot(ap), d2 = ac.dot(ap);
    if (d1 <= 0.0 && d2 <= 0.0) { wa = 1; wb = 0; wc = 0; return a; }
    const auto bp = p - b;
    const double d3 = ab.dot(bp), d4 = ac.dot(bp);
    if (d3 >= 0.0 && d4 <= d3) { wa = 0; wb = 1; wc = 0; return b; }
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        const double t = d1 / (d1 - d3); wa = 1 - t; wb = t; wc = 0; return a + ab * t;
    }
    const auto cp = p - c;
    const double d5 = ab.dot(cp), d6 = ac.dot(cp);
    if (d6 >= 0.0 && d5 <= d6) { wa = 0; wb = 0; wc = 1; return c; }
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        const double t = d2 / (d2 - d6); wa = 1 - t; wb = 0; wc = t; return a + ac * t;
    }
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        const double t = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        wa = 0; wb = 1 - t; wc = t; return b + (c - b) * t;
    }
    const double denom = va + vb + vc;
    if (std::abs(denom) < 1e-18) { wa = 1; wb = 0; wc = 0; return a; }
    wb = vb / denom; wc = vc / denom; wa = 1.0 - wb - wc;
    return a + ab * wb + ac * wc;
}

bool crossedTriangleSurface(
    const Vec3& previousCenter, const Vec3& currentCenter,
    const Vec3& a, const Vec3& b, const Vec3& c,
    double radius, Vec3& outNormal)
{
    constexpr double eps = 1e-12;
    const Vec3 cross = (b - a).cross(c - a);
    const double length = cross.length();
    if (length < eps)
        return false;
    const Vec3 normal = cross / length;
    const double previousDistance = (previousCenter - a).dot(normal);
    const double currentDistance = (currentCenter - a).dot(normal);
    // The sphere has to approach from the outer side of the triangle.
    if (previousDistance < radius || currentDistance >= radius)
        return false;
    const double denominator = previousDistance - currentDistance;
    if (denominator < eps)
        return false;
    const double t = (previousDistance - radius) / denominator;
    if (t < 0.0 || t > 1.0)
        return false;
    const Vec3 centerAtContact = previousCenter + (currentCenter - previousCenter) * t;
    const Vec3 contactPoint = centerAtContact - normal * radius;
    const Vec3 v0 = b - a, v1 = c - a, v2 = contactPoint - a;
    const double d00 = v0.dot(v0), d01 = v0.dot(v1), d11 = v1.dot(v1);
    const double d20 = v2.dot(v0), d21 = v2.dot(v1);
    const double denom = d00 * d11 - d01 * d01;
    if (std::abs(denom) < eps)
        return false;
    const double v = (d11 * d20 - d01 * d21) / denom;
    const double w = (d00 * d21 - d01 * d20) / denom;
    const double u = 1.0 - v - w;
    constexpr double tolerance = 1e-6;
    if (u < -tolerance || v < -tolerance || w < -tolerance)
        return false;
    outNormal = normal;
    return true;
}

Vec3 triangleNormal(const Vec3& a, const Vec3& b, const Vec3& c) {
    const auto n = (b - a).cross(c - a);
    const double length = n.length();
    if (length < 1e-12)
        return {0.0, 0.0, 0.0};
    return n / length;
}

double closedMeshVolume(const std::vector<soft_body::ParticleHot>& particles,
                        const std::vector<unsigned int>& indices) {
    double volume = 0.0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const Vec3& a = particles[indices[i]].position;
        const Vec3& b = particles[indices[i + 1]].position;
        const Vec3& c = particles[indices[i + 2]].position;
        volume += a.dot(b.cross(c));
    }
    return volume / 6.0;
}

// ---------------------------------------------------------------------------
// Mesh generation
// ---------------------------------------------------------------------------

struct UnitMesh {
    std::vector<Vec3> vertices;
    std::vector<unsigned int> triangles;
};

UnitMesh buildIcosphere(std::size_t frequency) {
    const double golden_ratio = (1.0 + std::sqrt(5.0)) * 0.5;
    std::vector<Vec3> ico = {
        {-1, golden_ratio, 0}, {1, golden_ratio, 0},
        {-1, -golden_ratio, 0}, {1, -golden_ratio, 0},
        {0, -1, golden_ratio}, {0, 1, golden_ratio},
        {0, -1, -golden_ratio}, {0, 1, -golden_ratio},
        {golden_ratio, 0, -1}, {golden_ratio, 0, 1},
        {-golden_ratio, 0, -1}, {-golden_ratio, 0, 1}
    };
    const std::vector<unsigned int> base_triangles = {
        0,11,5, 0,5,1, 0,1,7, 0,7,10, 0,10,11,
        1,5,9, 5,11,4, 11,10,2, 10,7,6, 7,1,8,
        3,9,4, 3,4,2, 3,2,6, 3,6,8, 3,8,9,
        4,9,5, 2,4,11, 6,2,10, 8,6,7, 9,8,1
    };
    for (auto& vertex : ico)
        vertex = vertex / vertex.length();

    UnitMesh mesh;
    using PositionKey = std::tuple<long long, long long, long long>;
    std::map<PositionKey, unsigned int> shared_vertices;
    const auto add_vertex = [&](const Vec3& position) {
        const PositionKey key{
            std::llround(position.x * 1e10),
            std::llround(position.y * 1e10),
            std::llround(position.z * 1e10)
        };
        const auto found = shared_vertices.find(key);
        if (found != shared_vertices.end())
            return found->second;
        const auto index = static_cast<unsigned int>(mesh.vertices.size());
        mesh.vertices.push_back(position);
        shared_vertices.emplace(key, index);
        return index;
    };

    mesh.triangles.reserve(20 * frequency * frequency * 3);
    mesh.vertices.reserve(10 * frequency * frequency + 2);
    for (std::size_t face = 0; face < base_triangles.size(); face += 3) {
        const auto& a = ico[base_triangles[face]];
        const auto& b = ico[base_triangles[face + 1]];
        const auto& c = ico[base_triangles[face + 2]];
        std::vector<std::vector<unsigned int>> grid(frequency + 1);
        for (std::size_t row = 0; row <= frequency; ++row) {
            grid[row].resize(row + 1);
            for (std::size_t column = 0; column <= row; ++column) {
                const auto point =
                    (a * static_cast<double>(frequency - row) +
                     b * static_cast<double>(row - column) +
                     c * static_cast<double>(column)) /
                    static_cast<double>(frequency);
                grid[row][column] = add_vertex(point / point.length());
            }
        }
        for (std::size_t row = 0; row < frequency; ++row) {
            for (std::size_t column = 0; column <= row; ++column) {
                mesh.triangles.insert(mesh.triangles.end(), {
                    grid[row][column], grid[row + 1][column], grid[row + 1][column + 1]
                });
                if (column < row) {
                    mesh.triangles.insert(mesh.triangles.end(), {
                        grid[row][column], grid[row + 1][column + 1], grid[row][column + 1]
                    });
                }
            }
        }
    }
    return mesh;
}

// Incremental convex hull for points in general position (all points on a
// sphere are hull vertices). O(n^2), fine for a few thousand points.
bool convexHull(const std::vector<Vec3>& points, std::vector<unsigned int>& out) {
    struct Face { unsigned int a, b, c; Vec3 n; double d; bool alive; };
    const std::size_t n = points.size();
    if (n < 4)
        return false;

    auto makeFace = [&](unsigned int a, unsigned int b, unsigned int c) {
        Vec3 normal = (points[b] - points[a]).cross(points[c] - points[a]);
        const double len = normal.length();
        normal = len > 0.0 ? normal / len : Vec3{};
        return Face{a, b, c, normal, normal.dot(points[a]), true};
    };

    // Initial tetrahedron from the first non-degenerate points.
    unsigned int i0 = 0, i1 = 1, i2 = 0, i3 = 0;
    bool found = false;
    for (unsigned int i = 2; i < n && !found; ++i) {
        if ((points[i1] - points[i0]).cross(points[i] - points[i0]).length() > 1e-9) {
            i2 = i;
            found = true;
        }
    }
    if (!found)
        return false;
    found = false;
    const Vec3 base_normal = (points[i1] - points[i0]).cross(points[i2] - points[i0]);
    for (unsigned int i = 0; i < n && !found; ++i) {
        if (std::abs(base_normal.dot(points[i] - points[i0])) > 1e-9) {
            i3 = i;
            found = true;
        }
    }
    if (!found)
        return false;

    std::vector<Face> faces;
    const Vec3 centroid = (points[i0] + points[i1] + points[i2] + points[i3]) / 4.0;
    auto addOriented = [&](unsigned int a, unsigned int b, unsigned int c) {
        Face f = makeFace(a, b, c);
        if (f.n.dot(points[a] - centroid) < 0.0)
            f = makeFace(a, c, b);
        faces.push_back(f);
    };
    addOriented(i0, i1, i2);
    addOriented(i0, i1, i3);
    addOriented(i0, i2, i3);
    addOriented(i1, i2, i3);

    std::vector<std::size_t> visible;
    std::set<std::pair<unsigned int, unsigned int>> visible_edges;
    for (unsigned int p = 0; p < n; ++p) {
        if (p == i0 || p == i1 || p == i2 || p == i3)
            continue;
        visible.clear();
        visible_edges.clear();
        for (std::size_t f = 0; f < faces.size(); ++f) {
            if (faces[f].alive && faces[f].n.dot(points[p]) - faces[f].d > 1e-12)
                visible.push_back(f);
        }
        if (visible.empty())
            continue; // interior point
        for (const std::size_t f : visible) {
            const Face& face = faces[f];
            visible_edges.insert({face.a, face.b});
            visible_edges.insert({face.b, face.c});
            visible_edges.insert({face.c, face.a});
        }
        for (const std::size_t f : visible)
            faces[f].alive = false;
        for (const auto& [u, v] : visible_edges) {
            if (visible_edges.count({v, u}) == 0)
                faces.push_back(makeFace(u, v, p)); // keeps the outward winding
        }
    }

    out.clear();
    for (const Face& f : faces) {
        if (f.alive)
            out.insert(out.end(), {f.a, f.b, f.c});
    }
    return true;
}

// Bullet btSoftBodyHelpers::CreateEllipsoid point set: 3 + res Hammersley points.
UnitMesh buildBulletEllipsoid(int res) {
    UnitMesh mesh;
    const int count = 3 + res;
    mesh.vertices.resize(static_cast<std::size_t>(count));
    const double pi = 3.14159265358979323846;
    for (int i = 0; i < count; ++i) {
        double p = 0.5, t = 0.0;
        for (int j = i; j; p *= 0.5, j >>= 1) {
            if (j & 1)
                t += p;
        }
        const double w = 2.0 * t - 1.0;
        const double a = (pi + 2.0 * i * pi) / count;
        const double s = std::sqrt(std::max(0.0, 1.0 - w * w));
        mesh.vertices[static_cast<std::size_t>(i)] = {s * std::cos(a), s * std::sin(a), w};
    }
    if (!convexHull(mesh.vertices, mesh.triangles))
        mesh.triangles.clear();
    return mesh;
}

// ---------------------------------------------------------------------------
// Body construction
// ---------------------------------------------------------------------------

// Bullet setTotalMass(mass, fromfaces = true): node mass proportional to the
// sum of adjacent |2A|.
void assignMassFromFaces(SoftBody& body, double total_mass) {
    auto& particles = body.solver.particles;
    std::vector<double> weight(particles.size(), 0.0);
    const auto& idx = body.triangle_indices;
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        const double twice_area =
            (particles[idx[i + 1]].position - particles[idx[i]].position)
                .cross(particles[idx[i + 2]].position - particles[idx[i]].position)
                .length();
        for (int k = 0; k < 3; ++k)
            weight[idx[i + k]] += twice_area;
    }
    double sum = 0.0;
    for (const double w : weight)
        sum += w;
    for (std::size_t i = 0; i < particles.size(); ++i) {
        const double mass = sum > 0.0 && weight[i] > 0.0
            ? total_mass * weight[i] / sum
            : total_mass / static_cast<double>(particles.size());
        particles[i].inverse_mass = 1.0 / mass;
    }
}

void computeRestNodeAreas(SoftBody& body) {
    const auto& particles = body.solver.particles;
    const auto& idx = body.triangle_indices;
    body.rest_node_area.assign(particles.size(), 0.0);
    std::vector<int> counts(particles.size(), 0);
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        const double twice_area =
            (particles[idx[i + 1]].position - particles[idx[i]].position)
                .cross(particles[idx[i + 2]].position - particles[idx[i]].position)
                .length();
        for (int k = 0; k < 3; ++k) {
            body.rest_node_area[idx[i + k]] += twice_area;
            ++counts[idx[i + k]];
        }
    }
    for (std::size_t i = 0; i < particles.size(); ++i) {
        if (counts[i] > 0)
            body.rest_node_area[i] /= counts[i];
    }
}

void addDistanceConstraint(SoftBody& body, std::size_t a, std::size_t b, double compliance) {
    const double rest =
        (body.solver.particles[b].position - body.solver.particles[a].position).length();
    body.solver.distance_constraints.push_back({
        static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b),
        rest, compliance, 0.0
    });
}

// One link per unique triangle edge (Bullet CreateFromTriMesh / ConvexHull).
// Returns node adjacency.
std::vector<std::vector<std::size_t>> addEdgeLinks(SoftBody& body, double compliance) {
    std::vector<std::vector<std::size_t>> adjacency(body.solver.particles.size());
    std::set<std::pair<std::size_t, std::size_t>> edges;
    const auto& idx = body.triangle_indices;
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        for (int k = 0; k < 3; ++k) {
            std::size_t a = idx[i + k];
            std::size_t b = idx[i + (k + 1) % 3];
            if (a > b)
                std::swap(a, b);
            if (edges.insert({a, b}).second) {
                addDistanceConstraint(body, a, b, compliance);
                adjacency[a].push_back(b);
                adjacency[b].push_back(a);
            }
        }
    }
    body.edge_constraint_count = body.solver.distance_constraints.size();
    return adjacency;
}

// Bullet generateBendingConstraints(2): links between nodes at graph distance 2.
void addBendingLinks(SoftBody& body,
                     const std::vector<std::vector<std::size_t>>& adjacency,
                     double compliance) {
    const std::size_t n = adjacency.size();
    std::vector<char> is_neighbor(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        for (const std::size_t k : adjacency[i])
            is_neighbor[k] = 1;
        std::set<std::size_t> second_ring;
        for (const std::size_t k : adjacency[i]) {
            for (const std::size_t j : adjacency[k]) {
                if (j > i && !is_neighbor[j])
                    second_ring.insert(j);
            }
        }
        for (const std::size_t j : second_ring)
            addDistanceConstraint(body, i, j, compliance);
        for (const std::size_t k : adjacency[i])
            is_neighbor[k] = 0;
    }
}

void colorBodyDistanceConstraints(SoftBody& body) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edge_keys;
    edge_keys.reserve(body.edge_constraint_count);
    for (std::size_t i = 0; i < body.edge_constraint_count; ++i) {
        const auto& constraint = body.solver.distance_constraints[i];
        const auto endpoints = std::minmax(
            constraint.particle_a, constraint.particle_b);
        edge_keys.emplace_back(endpoints.first, endpoints.second);
    }
    std::sort(edge_keys.begin(), edge_keys.end());
    body.solver.prepare_distance_coloring();

    body.edge_constraint_indices.clear();
    body.edge_constraint_indices.reserve(body.edge_constraint_count);
    body.edge_constraint_mask.assign(body.solver.distance_constraints.size(), 0);
    for (std::size_t i = 0; i < body.solver.distance_constraints.size(); ++i) {
        const auto& constraint = body.solver.distance_constraints[i];
        const auto endpoints = std::minmax(
            constraint.particle_a, constraint.particle_b);
        if (std::binary_search(
                edge_keys.begin(), edge_keys.end(),
                std::pair{endpoints.first, endpoints.second})) {
            body.edge_constraint_indices.push_back(i);
            body.edge_constraint_mask[i] = 1;
        }
    }
}

void addGlobalVolumeConstraint(SoftBody& body) {
    soft_body::SurfaceVolumeConstraint surface_volume;
    surface_volume.triangle_indices.reserve(body.triangle_indices.size());
    for (const unsigned int index : body.triangle_indices)
        surface_volume.triangle_indices.push_back(static_cast<std::uint32_t>(index));
    surface_volume.gradient_scratch.resize(body.solver.particles.size());
    surface_volume.compliance = body.params.volume_compliance;
    surface_volume.rest_volume =
        closedMeshVolume(body.solver.particles, body.triangle_indices);
    body.rest_volume = surface_volume.rest_volume;
    body.solver.surface_volume_constraints.push_back(std::move(surface_volume));
    body.is_closed = true;
}

void applyParams(SoftBody& body, const SoftBodyParams& params, bool set_compliance) {
    const double old_mass = body.params.total_mass;
    if (old_mass > 0.0 && std::abs(old_mass - params.total_mass) > 0.0) {
        const double scale = old_mass / static_cast<double>(params.total_mass);
        for (auto& p : body.solver.particles)
            p.inverse_mass *= scale;
    }
    body.params = params;
    body.solver.solver_iterations = params.solver_iterations;
    auto& constraints = body.solver.distance_constraints;
    for (auto& constraint : constraints) {
        if (set_compliance)
            constraint.compliance = params.bending_compliance;
        constraint.damping = params.constraint_damping;
    }
    if (set_compliance)
        for (const std::size_t index : body.edge_constraint_indices)
            constraints[index].compliance = params.edge_compliance;
    for (auto& c : body.solver.surface_volume_constraints) {
        c.compliance = params.volume_compliance;
        c.damping = params.constraint_damping;
        c.rest_scale = params.volume_rest_scale;
    }
}

SoftBody* registerBody(SoftWorld* world, std::unique_ptr<SoftBody> body) {
    body->normal_scratch.resize(body->solver.particles.size());
    body->ground_contacts.reserve(body->solver.particles.size());

    const std::size_t next_body_count = world->bodies.size() + 1;
    world->soft_contact_bounds.resize(next_body_count);
    if (next_body_count > 1) {
        std::size_t total_particle_count = body->solver.particles.size();
        for (const SoftBody* existing : world->bodies)
            total_particle_count += existing->solver.particles.size();
        const std::size_t maximum_contacts =
            total_particle_count * (next_body_count - 1);
        world->soft_contacts.reserve(maximum_contacts);
    }

    SoftBody* result = body.release();
    world->bodies.push_back(result);
    return result;
}

SoftBody* createClosedBody(SoftWorld* world,
                           const std::vector<Vec3>& positions,
                           std::vector<unsigned int> triangles,
                           const SoftBodyParams& params,
                           bool bending_links) {
    auto body = std::make_unique<SoftBody>();
    body->world = world;
    body->solver.gravity = world->gravity;
    body->params = params;
    body->solver.solver_iterations = params.solver_iterations;
    for (const auto& position : positions) {
        soft_body::Particle particle{};
        particle.position = position;
        particle.previous_position = position;
        body->solver.add_particle(particle);
    }
    body->triangle_indices = std::move(triangles);
    assignMassFromFaces(*body, params.total_mass);
    computeRestNodeAreas(*body);
    const auto adjacency = addEdgeLinks(*body, params.edge_compliance);
    if (bending_links)
        addBendingLinks(*body, adjacency, params.bending_compliance);
    colorBodyDistanceConstraints(*body);
    addGlobalVolumeConstraint(*body);
    applyParams(*body, params, false); // damping and volume target on the new constraints
    return registerBody(world, std::move(body));
}

double meanInverseMass(const SoftBody& body) {
    double sum = 0.0;
    for (const auto& p : body.solver.particles)
        sum += p.inverse_mass;
    return body.solver.particles.empty() ? 0.0 : sum / body.solver.particles.size();
}

// Bullet-matched box: kLST 0.08, piterations 4, kPR 12, kDP 0.001, kDF 1, margin 0.05.
SoftBodyParams bulletBoxParams(float total_mass) {
    SoftBodyParams p = defaultParams();
    p.total_mass = total_mass;
    const double mean_w = 8.0 / total_mass;
    p.edge_compliance = static_cast<float>(bulletLinkCompliance(0.08, 4, 2.0 * mean_w));
    p.bending_compliance = p.edge_compliance;
    p.pressure = 12.0f;
    p.damping = 0.001f;
    p.friction = 1.0f;
    p.contact_margin = 0.05f;
    p.solver_iterations = 10;
    p.enable_bending = 0;
    p.enable_volume = 0;
    return p;
}

// ---------------------------------------------------------------------------
// Simulation
// ---------------------------------------------------------------------------

void applyPressure(SoftBody& body, double h) {
    const double pressure = body.params.pressure;
    if (pressure <= 0.0 || !body.is_closed)
        return;
    auto& particles = body.solver.particles;
    auto& velocities = body.solver.velocities;
    const auto& idx = body.triangle_indices;
    const double volume = std::abs(closedMeshVolume(particles, idx));
    if (volume < 1e-12)
        return;
    auto& normals = body.normal_scratch;
    std::fill(normals.begin(), normals.end(), Vec3{});
    for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
        const Vec3 n = (particles[idx[i + 1]].position - particles[idx[i]].position)
                           .cross(particles[idx[i + 2]].position - particles[idx[i]].position);
        for (int k = 0; k < 3; ++k)
            normals[idx[i + k]] = normals[idx[i + k]] + n;
    }
    const double scale = pressure / volume;
    for (std::size_t i = 0; i < particles.size(); ++i) {
        auto& p = particles[i];
        const double len = normals[i].length();
        if (p.inverse_mass == 0.0 || len < 1e-12)
            continue;
        const Vec3 force = normals[i] * (body.rest_node_area[i] * scale / len);
        velocities[i] = velocities[i] + force * (p.inverse_mass * h);
    }
}

// Mueller et al. 2007, "Position Based Dynamics", sec. 3.5: blend each node's
// velocity towards the body's rigid motion (linear + angular). k in [0, 1] per
// substep; only deformation velocities are damped.
void applyShapeDamping(SoftBody& body, double k) {
    auto& particles = body.solver.particles;
    auto& velocities = body.solver.velocities;
    if (k <= 0.0 || particles.empty())
        return;
    double mass = 0.0;
    Vec3 x_cm{}, v_cm{};
    for (std::size_t i = 0; i < particles.size(); ++i) {
        const auto& p = particles[i];
        if (p.inverse_mass <= 0.0)
            continue;
        const double m = 1.0 / p.inverse_mass;
        mass += m;
        x_cm = x_cm + p.position * m;
        v_cm = v_cm + velocities[i] * m;
    }
    if (mass <= 0.0)
        return;
    x_cm = x_cm / mass;
    v_cm = v_cm / mass;

    // Angular momentum L and inertia tensor I (symmetric, upper triangle).
    Vec3 L{};
    double ixx = 0, iyy = 0, izz = 0, ixy = 0, ixz = 0, iyz = 0;
    for (std::size_t i = 0; i < particles.size(); ++i) {
        const auto& p = particles[i];
        if (p.inverse_mass <= 0.0)
            continue;
        const double m = 1.0 / p.inverse_mass;
        const Vec3 r = p.position - x_cm;
        L = L + r.cross(velocities[i]) * m;
        ixx += m * (r.y * r.y + r.z * r.z);
        iyy += m * (r.x * r.x + r.z * r.z);
        izz += m * (r.x * r.x + r.y * r.y);
        ixy -= m * r.x * r.y;
        ixz -= m * r.x * r.z;
        iyz -= m * r.y * r.z;
    }
    // omega = I^-1 L via the adjugate.
    const double c00 = iyy * izz - iyz * iyz;
    const double c01 = ixz * iyz - ixy * izz;
    const double c02 = ixy * iyz - ixz * iyy;
    const double det = ixx * c00 + ixy * c01 + ixz * c02;
    Vec3 omega{};
    if (std::abs(det) > 1e-12) {
        const double c11 = ixx * izz - ixz * ixz;
        const double c12 = ixy * ixz - ixx * iyz;
        const double c22 = ixx * iyy - ixy * ixy;
        omega = Vec3{c00 * L.x + c01 * L.y + c02 * L.z,
                     c01 * L.x + c11 * L.y + c12 * L.z,
                     c02 * L.x + c12 * L.y + c22 * L.z} / det;
    }
    for (std::size_t i = 0; i < particles.size(); ++i) {
        auto& p = particles[i];
        if (p.inverse_mass <= 0.0)
            continue;
        const Vec3 rigid = v_cm + omega.cross(p.position - x_cm);
        velocities[i] = velocities[i] + (rigid - velocities[i]) * k;
    }
}

void generateGroundContacts(SoftBody& body, double h) {
    body.ground_contacts.clear();
    const double margin = body.params.contact_margin;
    const auto& particles = body.solver.particles;
    const auto& velocities = body.solver.velocities;
    for (std::size_t i = 0; i < particles.size(); ++i) {
        const auto& p = particles[i];
        if (p.inverse_mass == 0.0)
            continue;
        const double slack = std::abs(velocities[i].y) * h + 1e-4;
        if (p.position.y < margin + slack)
            body.ground_contacts.push_back({i, 0.0, velocities[i].y});
    }
}

void solveGroundContacts(SoftBody& body, double h, double mu) {
    const double margin = body.params.contact_margin;
    const double alpha = body.params.contact_compliance / (h * h);
    auto& particles = body.solver.particles;
    const auto& previous_positions = body.solver.previous_positions;
    for (auto& c : body.ground_contacts) {
        auto& p = particles[c.particle];
        const double w = p.inverse_mass;
        const double C = p.position.y - margin;
        double dl = (-C - alpha * c.lambda) / (w + alpha);
        const double new_lambda = std::max(0.0, c.lambda + dl);
        dl = new_lambda - c.lambda;
        c.lambda = new_lambda;
        p.position.y += w * dl;
        if (c.lambda <= 0.0)
            continue;
        // Static friction (position level): stick while the tangential slip this
        // substep is below mu * normal correction.
        const double dx = p.position.x - previous_positions[c.particle].x;
        const double dz = p.position.z - previous_positions[c.particle].z;
        const double slip = std::sqrt(dx * dx + dz * dz);
        if (slip < mu * w * c.lambda) {
            p.position.x = previous_positions[c.particle].x;
            p.position.z = previous_positions[c.particle].z;
        }
    }
}

void groundContactVelocities(SoftBody& body, double h, double mu, double gravity) {
    auto& particles = body.solver.particles;
    auto& velocities = body.solver.velocities;
    const double e = body.params.restitution;
    for (const auto& c : body.ground_contacts) {
        if (c.lambda <= 0.0)
            continue;
        auto& p = particles[c.particle];
        const double correction = p.inverse_mass * c.lambda;
        // Dynamic friction: |dv_t| <= mu * |f_n| * h  with f_n = lambda / h^2.
        Vec3& velocity = velocities[c.particle];
        const double vt = std::sqrt(velocity.x * velocity.x + velocity.z * velocity.z);
        if (vt > 1e-12) {
            const double reduce = std::min(mu * correction / h, vt);
            velocity.x -= velocity.x / vt * reduce;
            velocity.z -= velocity.z / vt * reduce;
        }
        // Restitution on the normal component; small impacts get none (jitter).
        const double threshold = 2.0 * std::abs(gravity) * h;
        const double target = c.normal_velocity_before < -threshold
            ? -e * c.normal_velocity_before
            : 0.0;
        velocity.y = std::max(target, 0.0);
    }
}

BodyBounds computeBounds(const SoftBody& body) {
    BodyBounds box{body.solver.particles.front().position,
                   body.solver.particles.front().position};
    for (const auto& p : body.solver.particles) {
        box.min = {std::min(box.min.x, p.position.x), std::min(box.min.y, p.position.y),
                   std::min(box.min.z, p.position.z)};
        box.max = {std::max(box.max.x, p.position.x), std::max(box.max.y, p.position.y),
                   std::max(box.max.z, p.position.z)};
    }
    return box;
}

bool pointNearBounds(const Vec3& p, const BodyBounds& b, double r) {
    return p.x >= b.min.x - r && p.x <= b.max.x + r &&
           p.y >= b.min.y - r && p.y <= b.max.y + r &&
           p.z >= b.min.z - r && p.z <= b.max.z + r;
}

// Bullet VF_SS: nodes of one body against faces of the other, both orders.
void generateSoftContacts(SoftWorld* world) {
    world->soft_contacts.clear();

    const std::size_t count = world->bodies.size();

    if (count < 2)
        return;

    auto& bounds = world->soft_contact_bounds;
    bounds.clear();
    bounds.resize(count);

    for (std::size_t i = 0; i < count; ++i) {
        if (!world->bodies[i]->solver.particles.empty())
            bounds[i] = computeBounds(*world->bodies[i]);
    }

    for (std::size_t ia = 0; ia < count; ++ia) {
        SoftBody* nodes_body = world->bodies[ia];
        for (std::size_t ib = 0; ib < count; ++ib) {
            SoftBody* faces_body = world->bodies[ib];
            if (ia == ib || nodes_body->solver.particles.empty() ||
                faces_body->triangle_indices.empty())
                continue;
            const double margin =
                nodes_body->params.contact_margin + faces_body->params.contact_margin;
            const auto& nodes = nodes_body->solver.particles;
            const auto& verts = faces_body->solver.particles;
            const auto& node_previous = nodes_body->solver.previous_positions;
            const auto& face_previous = faces_body->solver.previous_positions;
            const auto& node_velocities = nodes_body->solver.velocities;
            const auto& face_velocities = faces_body->solver.velocities;
            const auto& idx = faces_body->triangle_indices;

            for (std::size_t n = 0; n < nodes.size(); ++n) {
                const auto& p = nodes[n];
                if (p.inverse_mass == 0.0)
                    continue;
                const double move = (p.position - node_previous[n]).length();
                const double threshold = margin + 2.0 * move;
                if (!pointNearBounds(p.position, bounds[ib], threshold))
                    continue;

                double best = threshold;
                SoftContact best_contact;
                bool have = false;
                for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
                    const auto& a = verts[idx[t]];
                    const auto& b = verts[idx[t + 1]];
                    const auto& c = verts[idx[t + 2]];
                    double wa, wb, wc;
                    const Vec3 q = closestPointOnTriangle(
                        p.position, a.position, b.position, c.position, wa, wb, wc);
                    const double distance = (p.position - q).length();
                    if (distance >= best)
                        continue;
                    const Vec3 normal = triangleNormal(a.position, b.position, c.position);
                    if (normal.length() < 0.5)
                        continue;
                    // Only accept nodes that started this substep outside the face.
                    const Vec3 q_prev = face_previous[idx[t]] * wa +
                                        face_previous[idx[t + 1]] * wb +
                                        face_previous[idx[t + 2]] * wc;
                    const Vec3 n_prev = triangleNormal(
                        face_previous[idx[t]], face_previous[idx[t + 1]],
                        face_previous[idx[t + 2]]);
                    if ((node_previous[n] - q_prev).dot(n_prev) < -0.5 * margin)
                        continue;
                    best = distance;
                    have = true;
                    best_contact.face = {idx[t], idx[t + 1], idx[t + 2]};
                    best_contact.weights = {wa, wb, wc};
                    best_contact.normal = normal;
                    const Vec3 face_velocity =
                        face_velocities[idx[t]] * wa +
                        face_velocities[idx[t + 1]] * wb +
                        face_velocities[idx[t + 2]] * wc;
                    best_contact.normal_velocity_before =
                        (node_velocities[n] - face_velocity).dot(normal);
                }
                if (!have)
                    continue;
                best_contact.node_body = nodes_body;
                best_contact.face_body = faces_body;
                best_contact.node = n;
                best_contact.margin = margin;
                best_contact.friction =
                    std::max(nodes_body->params.friction, faces_body->params.friction);
                best_contact.restitution = 0.5 * (nodes_body->params.restitution +
                                                  faces_body->params.restitution);
                best_contact.compliance = 0.5 * (nodes_body->params.contact_compliance +
                                                 faces_body->params.contact_compliance);
                world->soft_contacts.push_back(best_contact);
            }
        }
    }
}

void solveSoftContacts(SoftWorld* world, double h) {
    if (world->soft_contacts.empty())
        return;

    const double inv_h2 = 1.0 / (h * h);

    for (auto& c : world->soft_contacts) {
        auto& p = c.node_body->solver.particles[c.node];
        auto& verts = c.face_body->solver.particles;
        const auto& previous_positions = c.node_body->solver.previous_positions;
        const auto& face_previous = c.face_body->solver.previous_positions;
        soft_body::ParticleHot* f[3] = {
            &verts[c.face[0]], &verts[c.face[1]], &verts[c.face[2]]
        };
        const double wp = p.inverse_mass;
        double W = wp;
        for (int k = 0; k < 3; ++k)
            W += c.weights[k] * c.weights[k] * f[k]->inverse_mass;
        if (W < 1e-12)
            continue;
        Vec3 q{};
        for (int k = 0; k < 3; ++k)
            q = q + f[k]->position * c.weights[k];
        const double C = (p.position - q).dot(c.normal) - c.margin;
        const double alpha = c.compliance * inv_h2;
        double dl = (-C - alpha * c.lambda) / (W + alpha);
        const double new_lambda = std::max(0.0, c.lambda + dl);
        dl = new_lambda - c.lambda;
        c.lambda = new_lambda;
        p.position = p.position + c.normal * (wp * dl);
        for (int k = 0; k < 3; ++k)
            f[k]->position = f[k]->position - c.normal * (c.weights[k] * f[k]->inverse_mass * dl);
        if (c.lambda <= 0.0)
            continue;

        // Static friction on the relative tangential displacement.
        Vec3 q_now{}, q_prev{};
        for (int k = 0; k < 3; ++k) {
            q_now = q_now + f[k]->position * c.weights[k];
            q_prev = q_prev + face_previous[c.face[k]] * c.weights[k];
        }
        Vec3 rel = (p.position - previous_positions[c.node]) - (q_now - q_prev);
        rel = rel - c.normal * rel.dot(c.normal);
        if (rel.length() < c.friction * W * c.lambda) {
            const double inv_W = 1.0 / W;
            const Vec3 step = rel * inv_W;
            p.position = p.position - step * wp;
            for (int k = 0; k < 3; ++k)
                f[k]->position = f[k]->position + step * (c.weights[k] * f[k]->inverse_mass);
        }
    }
}

void softContactVelocities(SoftWorld* world, double h, double gravity) {
    if (world->soft_contacts.empty())
        return;

    const double inv_h = 1.0 / h;
    const double threshold = 2.0 * std::abs(gravity) * h;

    for (const auto& c : world->soft_contacts) {
        if (c.lambda <= 0.0)
            continue;
        auto& p = c.node_body->solver.particles[c.node];
        auto& verts = c.face_body->solver.particles;
        auto& node_velocities = c.node_body->solver.velocities;
        auto& face_velocities = c.face_body->solver.velocities;
        soft_body::ParticleHot* f[3] = {
            &verts[c.face[0]], &verts[c.face[1]], &verts[c.face[2]]
        };
        const double wp = p.inverse_mass;
        double W = wp;
        Vec3 face_velocity{};
        for (int k = 0; k < 3; ++k) {
            W += c.weights[k] * c.weights[k] * f[k]->inverse_mass;
            face_velocity = face_velocity +
                            face_velocities[c.face[k]] * c.weights[k];
        }
        if (W < 1e-12)
            continue;
        const Vec3 v_rel = node_velocities[c.node] - face_velocity;
        const double vn = v_rel.dot(c.normal);
        const Vec3 vt = v_rel - c.normal * vn;
        const double vt_len = vt.length();
        Vec3 dv{};
        if (vt_len > 1e-12) {
            const double reduce = std::min(c.friction * W * c.lambda * inv_h, vt_len);
            dv = dv - vt * (reduce / vt_len);
        }
        const double target = c.normal_velocity_before < -threshold
            ? -c.restitution * c.normal_velocity_before
            : 0.0;
        if (vn < target)
            dv = dv + c.normal * (target - vn);
        // Distribute the relative velocity change like an impulse.
        const double inv_W = 1.0 / W;
        const Vec3 impulse = dv * inv_W;
        node_velocities[c.node] = node_velocities[c.node] + impulse * wp;
        for (int k = 0; k < 3; ++k)
            face_velocities[c.face[k]] =
                face_velocities[c.face[k]] -
                impulse * (c.weights[k] * f[k]->inverse_mass);
    }
}

void resolveSphereMeshContacts(SoftWorld* world) {
    world->sphere_mesh_contact_count = 0;
    constexpr double eps = 1e-9;
    for (SoftRigidBody* sphere : world->rigid_bodies) {
        if (sphere->radius <= 0.0)
            continue;
        const double rigidInvMass = sphere->mass > 0.0 ? 1.0 / sphere->mass : 0.0;
        for (SoftBody* body : world->bodies) {
            auto& particles = body->solver.particles;
            const auto& indices = body->triangle_indices;
            // A few passes reduce the remaining penetration after neighbouring
            // triangles and the rigid body have both been corrected.
            for (int iteration = 0; iteration < 3; ++iteration) {
                bool changed = false;
                for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
                    const auto ia = indices[t], ib = indices[t + 1], ic = indices[t + 2];
                    if (ia >= particles.size() || ib >= particles.size() || ic >= particles.size())
                        continue;
                    auto& a = particles[ia];
                    auto& b = particles[ib];
                    auto& c = particles[ic];
                    double wa = 0, wb = 0, wc = 0;
                    const auto q = closestPointOnTriangle(
                        sphere->position, a.position, b.position, c.position, wa, wb, wc);
                    const auto delta = sphere->position - q;
                    const double d = delta.length();

                    Vec3 normal{};
                    double depth = 0.0;
                    const bool overlapping = d < sphere->radius;
                    Vec3 crossingNormal{};
                    const bool crossed = crossedTriangleSurface(
                        sphere->previous_position, sphere->position,
                        a.position, b.position, c.position, sphere->radius, crossingNormal);
                    if (!overlapping && !crossed)
                        continue;
                    const auto surfaceNormal = triangleNormal(a.position, b.position, c.position);
                    if (surfaceNormal.length() < eps)
                        continue;
                    if (crossed) {
                        normal = crossingNormal;
                        depth = sphere->radius - (sphere->position - q).dot(normal);
                    } else {
                        // Only accept contacts from the outer side of the surface.
                        if ((sphere->position - q).dot(surfaceNormal) < 0.0)
                            continue;
                        normal = d > eps ? delta / d : surfaceNormal;
                        depth = sphere->radius - d;
                    }
                    if (depth <= 0.0)
                        continue;

                    const double invA = std::max(0.0, a.inverse_mass);
                    const double invB = std::max(0.0, b.inverse_mass);
                    const double invC = std::max(0.0, c.inverse_mass);
                    const double effective =
                        rigidInvMass + wa * wa * invA + wb * wb * invB + wc * wc * invC;
                    if (effective <= eps)
                        continue;
                    ++world->sphere_mesh_contact_count;
                    const auto correction = normal * (depth / effective);
                    if (rigidInvMass > 0.0)
                        sphere->position = sphere->position + correction * rigidInvMass;
                    if (invA > 0.0) a.position = a.position - correction * (wa * invA);
                    if (invB > 0.0) b.position = b.position - correction * (wb * invB);
                    if (invC > 0.0) c.position = c.position - correction * (wc * invC);
                    changed = true;
                }
                if (!changed)
                    break;
            }
        }
        // Re-enforce the ground after mesh contact.
        if (sphere->position.y < sphere->radius) {
            sphere->position.y = sphere->radius;
            if (sphere->velocity.y < 0.0)
                sphere->velocity.y = 0.0;
        }
    }
}

void substep(SoftWorld* world, double h, double& predict_s, double& constraint_s,
             double& collision_s, double& update_s) {
    using clock = std::chrono::steady_clock;
    const auto seconds = [](clock::time_point a, clock::time_point b) {
        return std::chrono::duration<double>(b - a).count();
    };
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    const bool profile_phases = world->benchmark_phase_timing_enabled;
    auto phase_start = profile_phases ? clock::now() : clock::time_point{};
#endif
    const auto t0 = clock::now();

    for (SoftBody* body : world->bodies) {
        for (auto& c : body->solver.distance_constraints)
            c.lambda = 0.0;
        for (auto& c : body->solver.volume_constraints)
            c.lambda = 0.0;
        for (auto& c : body->solver.surface_volume_constraints)
            c.lambda = 0.0;
        applyPressure(*body, h);
        body->solver.predict_positions(h);
    }

    const Vec3 gravity_h = world->gravity * h;
    for (SoftRigidBody* body : world->rigid_bodies) {
        body->previous_position = body->position;
        if (body->mass == 0.0)
            continue;
        body->velocity = body->velocity + gravity_h;
        body->position = body->position + body->velocity * h;
        if (body->position.y < body->radius) {
            body->position.y = body->radius;
            if (body->velocity.y < 0.0)
                body->velocity.y = 0.0;
        }
    }
    const auto t1 = clock::now();
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.prediction_ms +=
            seconds(phase_start, t1) * 1000.0;
        phase_start = clock::now();
    }
#endif

    for (SoftBody* body : world->bodies)
        body->solver.prepare_distance_constraint_math(h);

    for (SoftBody* body : world->bodies)
        generateGroundContacts(*body, h);
    generateSoftContacts(world);
    const auto t2 = clock::now();
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.contacts_ms +=
            seconds(phase_start, t2) * 1000.0;
    }
#endif

    int max_iterations = 0;
    for (SoftBody* body : world->bodies)
        max_iterations = std::max(max_iterations, body->solver.solver_iterations);
    const double ground_friction = world->settings.ground_friction;
    for (int iteration = 0; iteration < max_iterations; ++iteration) {
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
        if (profile_phases)
            phase_start = clock::now();
#endif
        for (SoftBody* body : world->bodies)
            solveGroundContacts(*body, h, body->params.friction * ground_friction);
        if (!world->soft_contacts.empty())
            solveSoftContacts(world, h);
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
        if (profile_phases) {
            world->benchmark_phase_timings.contacts_ms +=
                seconds(phase_start, clock::now()) * 1000.0;
        }
#endif
        for (SoftBody* body : world->bodies) {
            if (iteration >= body->solver.solver_iterations)
                continue;
            const auto* include_mask = body->params.enable_bending
                ? nullptr
                : &body->edge_constraint_mask;
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
            if (profile_phases)
                phase_start = clock::now();
#endif
            body->solver.solve_prepared_distance_constraints(include_mask);
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
            if (profile_phases) {
                world->benchmark_phase_timings.distance_constraints_ms +=
                    seconds(phase_start, clock::now()) * 1000.0;
            }
#endif
            body->solver.solve_volume_constraints(h);
            if (body->params.enable_volume) {
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
                if (profile_phases)
                    phase_start = clock::now();
#endif
                body->solver.solve_surface_volume_constraints(h);
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
                if (profile_phases) {
                    world->benchmark_phase_timings.surface_volume_constraints_ms +=
                        seconds(phase_start, clock::now()) * 1000.0;
                }
#endif
            }
        }
    }
    const auto t3 = clock::now();

#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases)
        phase_start = clock::now();
#endif
    resolveSphereMeshContacts(world);
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.contacts_ms +=
            seconds(phase_start, clock::now()) * 1000.0;
        phase_start = clock::now();
    }
#endif
    const double inv_h = 1.0 / h;
    for (SoftRigidBody* body : world->rigid_bodies) {
        if (body->mass == 0.0) {
            body->velocity = {0.0, 0.0, 0.0};
            continue;
        }
        body->velocity = (body->position - body->previous_position) * inv_h;
        if (body->position.y <= body->radius + 1e-8 && body->velocity.y < 0.0)
            body->velocity.y = 0.0;
    }
    const auto t4 = clock::now();
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.velocity_update_ms +=
            seconds(phase_start, t4) * 1000.0;
        phase_start = clock::now();
    }
#endif

    const double gravity = world->gravity.y;
    for (SoftBody* body : world->bodies) {
        body->solver.update_velocities(h);
    }
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.velocity_update_ms +=
            seconds(phase_start, clock::now()) * 1000.0;
        phase_start = clock::now();
    }
#endif
    for (SoftBody* body : world->bodies) {
        groundContactVelocities(*body, h, body->params.friction * ground_friction, gravity);
    }
    if (!world->soft_contacts.empty())
        softContactVelocities(world, h, gravity);
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.contacts_ms +=
            seconds(phase_start, clock::now()) * 1000.0;
        phase_start = clock::now();
    }
#endif
    for (SoftBody* body : world->bodies) {
        applyShapeDamping(*body, body->params.shape_damping);
        if (body->params.damping <= 0.0f)
            continue;
        // Bullet kDP style, applied once per substep.
        const double factor = 1.0 - static_cast<double>(body->params.damping);
        for (auto& velocity : body->solver.velocities)
            velocity = velocity * factor;
    }
    const auto t5 = clock::now();
#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
    if (profile_phases) {
        world->benchmark_phase_timings.velocity_update_ms +=
            seconds(phase_start, t5) * 1000.0;
    }
#endif

    predict_s += seconds(t0, t1);
    collision_s += seconds(t1, t2) + seconds(t3, t4);
    constraint_s += seconds(t2, t3);
    update_s += seconds(t4, t5);
}

} // namespace

extern "C" {

SoftWorld* softWorldCreate(SoftVec3 gravity) {
    try {
        auto world = std::make_unique<SoftWorld>();
        world->gravity = toXPBD(gravity);
        return world.release();
    }
    catch (...) {
        return nullptr;
    }
}

void softWorldSetGravity(SoftWorld* world, SoftVec3 gravity) {
    if (world == nullptr)
        return;
    world->gravity = toXPBD(gravity);
    for (SoftBody* body : world->bodies)
        body->solver.gravity = world->gravity;
}

int softWorldSetSettings(SoftWorld* world, const SoftWorldSettings* settings) {
    if (world == nullptr || settings == nullptr ||
        settings->substeps < 1 || settings->substeps > 256 ||
        !std::isfinite(settings->ground_friction) ||
        settings->ground_friction < 0.0f || settings->ground_friction > 2.0f)
        return 0;
    world->settings = *settings;
    return 1;
}

int softWorldGetSettings(const SoftWorld* world, SoftWorldSettings* out_settings) {
    if (world == nullptr || out_settings == nullptr)
        return 0;
    *out_settings = world->settings;
    return 1;
}

int softWorldStep(SoftWorld* world, float timestep_seconds) {
    if (world == nullptr || !std::isfinite(timestep_seconds) || timestep_seconds <= 0.0f)
        return 0;

    try {
        const auto start = std::chrono::steady_clock::now();
        const int substeps = std::max(1, world->settings.substeps);
        const double h = static_cast<double>(timestep_seconds) / substeps;
        double predict_s = 0.0, constraint_s = 0.0, collision_s = 0.0, update_s = 0.0;
        for (int s = 0; s < substeps; ++s)
            substep(world, h, predict_s, constraint_s, collision_s, update_s);
        const auto end = std::chrono::steady_clock::now();

        world->stats.total_ms = std::chrono::duration<float, std::milli>(end - start).count();
        world->stats.prediction_ms = static_cast<float>(predict_s * 1000.0);
        world->stats.constraints_ms = static_cast<float>(constraint_s * 1000.0);
        world->stats.collision_ms = static_cast<float>(collision_s * 1000.0);
        world->stats.update_ms = static_cast<float>(update_s * 1000.0);
        world->stats.node_count = 0;
        world->stats.face_count = 0;
        for (const SoftBody* body : world->bodies) {
            world->stats.node_count += body->solver.particles.size();
            world->stats.face_count += body->triangle_indices.size() / 3;
        }
        return 1;
    }
    catch (...) {
        return 0;
    }
}

int softWorldGetStats(const SoftWorld* world, SoftWorldStats* out_stats) {
    if (world == nullptr || out_stats == nullptr)
        return 0;
    *out_stats = world->stats;
    return 1;
}

SoftBody* softBodyCreateCubeEx(SoftWorld* world,
                               SoftVec3 center,
                               SoftVec3 half_extents,
                               const SoftBodyParams* params) {
    if (world == nullptr || params == nullptr || !validParams(*params) ||
        !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) ||
        !std::isfinite(half_extents.x) || !std::isfinite(half_extents.y) ||
        !std::isfinite(half_extents.z) ||
        half_extents.x <= 0.0f || half_extents.y <= 0.0f || half_extents.z <= 0.0f)
        return nullptr;

    try {
        const double cx = center.x, cy = center.y, cz = center.z;
        const double hx = half_extents.x, hy = half_extents.y, hz = half_extents.z;
        const std::vector<Vec3> positions = {
            {cx - hx, cy - hy, cz - hz}, {cx + hx, cy - hy, cz - hz},
            {cx + hx, cy + hy, cz - hz}, {cx - hx, cy + hy, cz - hz},
            {cx - hx, cy - hy, cz + hz}, {cx + hx, cy - hy, cz + hz},
            {cx + hx, cy + hy, cz + hz}, {cx - hx, cy + hy, cz + hz}
        };
        std::vector<unsigned int> triangles = {
            0, 2, 1,  0, 3, 2,
            4, 5, 6,  4, 6, 7,
            0, 1, 5,  0, 5, 4,
            3, 7, 6,  3, 6, 2,
            0, 4, 7,  0, 7, 3,
            1, 2, 6,  1, 6, 5
        };
        // Like Bullet's CreateFromConvexHull box: 18 edge links (12 box edges +
        // 6 face diagonals), no bending links.
        return createClosedBody(world, positions, std::move(triangles), *params, false);
    }
    catch (...) {
        return nullptr;
    }
}

SoftBody* softBodyCreateCube(SoftWorld* world,
                             SoftVec3 center,
                             SoftVec3 half_extents,
                             float total_mass) {
    if (!std::isfinite(total_mass) || total_mass <= 0.0f)
        return nullptr;
    const SoftBodyParams params = bulletBoxParams(total_mass);
    return softBodyCreateCubeEx(world, center, half_extents, &params);
}

SoftBody* softBodyCreateSphereEx(SoftWorld* world, const SoftSphereDesc* desc) {
    if (world == nullptr || desc == nullptr || !validParams(desc->params) ||
        !std::isfinite(desc->center_x) || !std::isfinite(desc->center_y) ||
        !std::isfinite(desc->center_z) || !std::isfinite(desc->radius) ||
        desc->radius <= 0.0f)
        return nullptr;

    UnitMesh mesh;
    if (desc->mesh_type == SOFT_SPHERE_MESH_ICOSPHERE) {
        if (desc->resolution < 1 || desc->resolution > 16)
            return nullptr;
        mesh = buildIcosphere(static_cast<std::size_t>(desc->resolution));
    } else if (desc->mesh_type == SOFT_SPHERE_MESH_BULLET_ELLIPSOID) {
        if (desc->resolution < 4 || desc->resolution > 4096)
            return nullptr;
        mesh = buildBulletEllipsoid(desc->resolution);
    } else {
        return nullptr;
    }
    if (mesh.triangles.empty())
        return nullptr;

    try {
        // Make every triangle wind outward.
        for (std::size_t i = 0; i < mesh.triangles.size(); i += 3) {
            const auto& pa = mesh.vertices[mesh.triangles[i]];
            const auto& pb = mesh.vertices[mesh.triangles[i + 1]];
            const auto& pc = mesh.vertices[mesh.triangles[i + 2]];
            if ((pb - pa).cross(pc - pa).dot(pa + pb + pc) < 0.0)
                std::swap(mesh.triangles[i + 1], mesh.triangles[i + 2]);
        }
        const Vec3 center{desc->center_x, desc->center_y, desc->center_z};
        std::vector<Vec3> positions;
        positions.reserve(mesh.vertices.size());
        for (const auto& v : mesh.vertices)
            positions.push_back(v * static_cast<double>(desc->radius) + center);
        SoftBody* body = createClosedBody(world, positions, std::move(mesh.triangles),
                                          desc->params, true);
        if (body != nullptr)
            body->is_configurable_sphere = true;
        return body;
    }
    catch (...) {
        return nullptr;
    }
}

SoftBody* softBodyCreateSphere(SoftWorld* world,
                               SoftVec3 center,
                               float radius,
                               size_t frequency,
                               float total_mass,
                               float edge_compliance,
                               float bending_compliance,
                               float volume_compliance,
                               size_t solver_iterations,
                               float restitution,
                               float ground_friction,
                               float velocity_damping) {
    if (frequency < 1 || frequency > 16 || solver_iterations < 1 || solver_iterations > 64 ||
        !std::isfinite(velocity_damping) || velocity_damping < 0.0f || velocity_damping >= 1.0f ||
        !std::isfinite(ground_friction) || ground_friction < 0.0f || ground_friction > 1.0f)
        return nullptr;
    SoftSphereDesc desc{};
    desc.center_x = center.x;
    desc.center_y = center.y;
    desc.center_z = center.z;
    desc.radius = radius;
    desc.mesh_type = SOFT_SPHERE_MESH_ICOSPHERE;
    desc.resolution = static_cast<int>(frequency);
    desc.params = defaultParams();
    desc.params.total_mass = total_mass;
    desc.params.edge_compliance = edge_compliance;
    desc.params.bending_compliance = bending_compliance;
    desc.params.volume_compliance = volume_compliance;
    desc.params.solver_iterations = static_cast<int>(solver_iterations);
    desc.params.restitution = restitution;
    desc.params.friction = ground_friction;
    desc.params.damping = velocity_damping;
    desc.params.enable_volume = 1;
    return softBodyCreateSphereEx(world, &desc);
}

int softBodySetParams(SoftBody* body, const SoftBodyParams* params) {
    if (body == nullptr || params == nullptr || !validParams(*params))
        return 0;
    applyParams(*body, *params, true);
    return 1;
}

int softBodyGetParams(const SoftBody* body, SoftBodyParams* out_params) {
    if (body == nullptr || out_params == nullptr)
        return 0;
    *out_params = body->params;
    return 1;
}

int softBodySetSphereParameters(SoftBody* body,
                                float total_mass,
                                float edge_compliance,
                                float bending_compliance,
                                float volume_compliance,
                                size_t solver_iterations,
                                float restitution,
                                float ground_friction,
                                float velocity_damping) {
    if (body == nullptr || !body->is_configurable_sphere ||
        solver_iterations < 1 || solver_iterations > 64 ||
        !std::isfinite(ground_friction) || ground_friction < 0.0f || ground_friction > 1.0f)
        return 0;
    SoftBodyParams params = body->params;
    params.total_mass = total_mass;
    params.edge_compliance = edge_compliance;
    params.bending_compliance = bending_compliance;
    params.volume_compliance = volume_compliance;
    params.solver_iterations = static_cast<int>(solver_iterations);
    params.restitution = restitution;
    params.friction = ground_friction;
    params.damping = velocity_damping;
    return softBodySetParams(body, &params);
}

float softBodyGetMeanInverseMass(const SoftBody* body) {
    return body == nullptr ? 0.0f : static_cast<float>(meanInverseMass(*body));
}

float softBodyGetRestVolume(const SoftBody* body) {
    return body == nullptr ? 0.0f : static_cast<float>(body->rest_volume);
}

size_t softBodyGetEdgeConstraintCount(const SoftBody* body) {
    return body == nullptr ? 0 : body->edge_constraint_count;
}

size_t softBodyGetBendingConstraintCount(const SoftBody* body) {
    return body == nullptr
        ? 0
        : body->solver.distance_constraints.size() - body->edge_constraint_count;
}

SoftBody* softBodyCreateCloth(SoftWorld* world,
                              SoftVec3 origin,
                              float width,
                              float height,
                              size_t segments_x,
                              size_t segments_y,
                              float total_mass) {
    if (world == nullptr ||
        !std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
        !std::isfinite(width) || !std::isfinite(height) || !std::isfinite(total_mass) ||
        width <= 0.0f || height <= 0.0f || total_mass <= 0.0f ||
        segments_x < 1 || segments_y < 1 || segments_x > 128 || segments_y > 128)
        return nullptr;

    try {
        auto body = std::make_unique<SoftBody>();
        body->world = world;
        body->solver.gravity = world->gravity;
        body->params = defaultParams();
        body->params.total_mass = total_mass;
        body->solver.solver_iterations = body->params.solver_iterations;

        const std::size_t columns = segments_x + 1;
        const std::size_t rows = segments_y + 1;
        const std::size_t particle_count = columns * rows;
        const double inverse_mass =
            static_cast<double>(particle_count) / static_cast<double>(total_mass);
        const double dx = static_cast<double>(width) / static_cast<double>(segments_x);
        const double dy = static_cast<double>(height) / static_cast<double>(segments_y);

        // The cloth lies in the XY plane; origin is its lower-left corner.
        for (std::size_t y = 0; y < rows; ++y) {
            for (std::size_t x = 0; x < columns; ++x) {
                soft_body::Particle particle{};
                particle.position = {
                    static_cast<double>(origin.x) + x * dx,
                    static_cast<double>(origin.y) + y * dy,
                    static_cast<double>(origin.z)
                };
                particle.previous_position = particle.position;
                particle.inverse_mass = inverse_mass;
                body->solver.add_particle(particle);
            }
        }

        auto index = [&](std::size_t x, std::size_t y) { return y * columns + x; };
        for (std::size_t y = 0; y < segments_y; ++y) {
            for (std::size_t x = 0; x < segments_x; ++x) {
                const auto a = static_cast<unsigned int>(index(x, y));
                const auto b = static_cast<unsigned int>(index(x + 1, y));
                const auto c = static_cast<unsigned int>(index(x, y + 1));
                const auto d = static_cast<unsigned int>(index(x + 1, y + 1));
                body->triangle_indices.insert(body->triangle_indices.end(), {a, b, c, b, d, c});
            }
        }

        const double compliance = body->params.edge_compliance;
        // Structural and shear links.
        for (std::size_t y = 0; y < rows; ++y) {
            for (std::size_t x = 0; x < columns; ++x) {
                if (x + 1 < columns)
                    addDistanceConstraint(*body, index(x, y), index(x + 1, y), compliance);
                if (y + 1 < rows)
                    addDistanceConstraint(*body, index(x, y), index(x, y + 1), compliance);
            }
        }
        for (std::size_t y = 0; y < segments_y; ++y) {
            for (std::size_t x = 0; x < segments_x; ++x) {
                addDistanceConstraint(*body, index(x, y), index(x + 1, y + 1), compliance);
                addDistanceConstraint(*body, index(x + 1, y), index(x, y + 1), compliance);
            }
        }
        body->edge_constraint_count = body->solver.distance_constraints.size();
        // Bending links two cells apart.
        for (std::size_t y = 0; y < rows; ++y) {
            for (std::size_t x = 0; x < columns; ++x) {
                if (x + 2 < columns)
                    addDistanceConstraint(*body, index(x, y), index(x + 2, y), compliance);
                if (y + 2 < rows)
                    addDistanceConstraint(*body, index(x, y), index(x, y + 2), compliance);
            }
        }
        colorBodyDistanceConstraints(*body);
        return registerBody(world, std::move(body));
    }
    catch (...) {
        return nullptr;
    }
}

SoftRigidBody* softRigidBodyCreateSphere(SoftWorld* world,
                                         SoftVec3 center,
                                         float radius,
                                         float mass) {
    if (!world ||
        !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) ||
        !std::isfinite(radius) || !std::isfinite(mass) || radius <= 0.0f || mass < 0.0f)
        return nullptr;

    try {
        auto body = std::make_unique<SoftRigidBody>();
        body->world = world;
        body->position = toXPBD(center);
        body->previous_position = body->position;
        body->radius = radius;
        body->mass = mass;
        SoftRigidBody* result = body.release();
        world->rigid_bodies.push_back(result);
        return result;
    }
    catch (...) {
        return nullptr;
    }
}

void softRigidBodyDestroy(SoftRigidBody* body) {
    if (!body)
        return;
    if (body->world) {
        auto& bodies = body->world->rigid_bodies;
        const auto it = std::find(bodies.begin(), bodies.end(), body);
        if (it != bodies.end())
            bodies.erase(it);
    }
    delete body;
}

int softRigidBodyGetPosition(const SoftRigidBody* body, SoftVec3* out_position) {
    if (!body || !out_position)
        return 0;
    *out_position = fromXPBD(body->position);
    return 1;
}

void softBodyDestroy(SoftBody* body) {
    if (body == nullptr)
        return;
    if (body->world != nullptr) {
        auto& bodies = body->world->bodies;
        const auto it = std::find(bodies.begin(), bodies.end(), body);
        if (it != bodies.end())
            bodies.erase(it);
        // Contacts may reference this body until the next substep regenerates them.
        body->world->soft_contacts.clear();
    }
    delete body;
}

void softWorldDestroy(SoftWorld* world) {
    if (world == nullptr)
        return;
    while (!world->bodies.empty())
        softBodyDestroy(world->bodies.back());
    while (!world->rigid_bodies.empty())
        softRigidBodyDestroy(world->rigid_bodies.back());
    delete world;
}

size_t softBodyGetNodeCount(const SoftBody* body) {
    return body == nullptr ? 0 : body->solver.particles.size();
}

size_t softBodyGetFaceCount(const SoftBody* body) {
    return body == nullptr ? 0 : body->triangle_indices.size() / 3;
}

size_t softBodyCopyNodePositions(const SoftBody* body,
                                 SoftVec3* destination,
                                 size_t destination_count) {
    if (body == nullptr || destination == nullptr)
        return 0;
    const std::size_t count = std::min(destination_count, body->solver.particles.size());
    for (std::size_t i = 0; i < count; ++i)
        destination[i] = fromXPBD(body->solver.particles[i].position);
    return count;
}

size_t softBodyCopyIndices(const SoftBody* body,
                           unsigned int* destination,
                           size_t destination_count) {
    if (body == nullptr || destination == nullptr)
        return 0;
    const std::size_t count = std::min(destination_count, body->triangle_indices.size());
    const std::size_t complete_count = (count / 3) * 3;
    std::copy_n(body->triangle_indices.begin(), complete_count, destination);
    return complete_count;
}

} // extern "C"

#ifdef SOFT_BODY_BENCHMARK_PHASE_TIMINGS
namespace soft_body::benchmark {

void enable_phase_timings(SoftWorld* world, bool enabled) {
    if (world == nullptr)
        return;
    world->benchmark_phase_timing_enabled = enabled;
    if (enabled)
        world->benchmark_phase_timings = {};
}

PhaseTimings get_phase_timings(const SoftWorld* world) {
    return world == nullptr ? PhaseTimings{} : world->benchmark_phase_timings;
}

} // namespace soft_body::benchmark
#endif
