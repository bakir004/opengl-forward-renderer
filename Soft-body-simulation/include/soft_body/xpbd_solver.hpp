
#pragma once

#include <cstdint>
#include <initializer_list>
#include <vector>
#include <cstddef>
#include <limits>
#include "soft_body/particle.hpp"

namespace soft_body {

struct DistanceConstraint {
    std::uint32_t particle_a;
    std::uint32_t particle_b;

    double rest_length;
    double compliance = 0.0;
    double lambda = 0.0;
    // XPBD constraint damping (Macklin et al. 2016): gamma = compliance * damping / dt.
    double damping = 0.0;
    double cached_alpha = 0.0;
    double cached_gamma = 0.0;
    double cached_inv_denom = 0.0;
};



struct VolumeConstraint {
    std::uint32_t particle_a;
    std::uint32_t particle_b;
    std::uint32_t particle_c;
    std::uint32_t particle_d;

    double rest_volume;
    double compliance = 0.0;
    double lambda = 0.0;
};

struct SurfaceVolumeConstraint {
    std::vector<std::uint32_t> triangle_indices;
    std::vector<Vec3> gradient_scratch;
    double rest_volume = 0.0;
    double compliance = 0.0;
    double lambda = 0.0;
    // XPBD constraint damping (Macklin et al. 2016): gamma = compliance * damping / dt.
    double damping = 0.0;
    // Target volume = rest_scale * rest_volume (pressure-like inflation, 1 = rest).
    double rest_scale = 1.0;
};

struct ParticleHot {
    Vec3 position;
    double inverse_mass = 1.0;
};
static_assert(sizeof(ParticleHot) == 32, "Hot particle storage must stay 32 bytes");

class XPBDSolver {
public:
    std::vector<ParticleHot> particles;
    std::vector<Vec3> previous_positions;
    std::vector<Vec3> velocities;
    std::vector<DistanceConstraint> distance_constraints;
    std::vector<VolumeConstraint> volume_constraints;
    std::vector<SurfaceVolumeConstraint> surface_volume_constraints;

    Vec3 gravity{0.0, -9.81, 0.0};

    int solver_iterations = 10;

    void add_particle(const Particle& particle);
    void set_particles(std::initializer_list<Particle> new_particles);
    void prepare_distance_coloring();
    void prepare_distance_constraint_math(double dt);
    const std::vector<std::size_t>& distance_color_offsets() const;

    void step(double dt);

    // Exposed for adapters that need to insert collision handling between
    // prediction, constraint solving, and velocity integration.
    void predict_positions(double dt);
    void solve_distance_constraints(double dt);
    void solve_prepared_distance_constraints(
        const std::vector<std::uint8_t>* include_mask = nullptr);
    void update_velocities(double dt);
    void solve_volume_constraints(double dt);
    void solve_surface_volume_constraints(double dt);

private:
    bool has_distance_damping_ = false;
    std::size_t colored_particle_count_ = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> distance_color_offsets_;
    std::vector<std::uint32_t> colored_particle_a_;
    std::vector<std::uint32_t> colored_particle_b_;
    std::vector<std::size_t> adjacency_offsets_;
    std::vector<std::size_t> adjacency_constraints_;
    std::vector<std::size_t> adjacency_cursor_;
    std::vector<std::size_t> constraint_colors_;
    std::vector<std::size_t> color_marks_;
    std::vector<std::size_t> color_counts_;
    std::vector<std::size_t> color_write_offsets_;
    std::vector<DistanceConstraint> distance_reorder_scratch_;
};

} // namespace soft_body
