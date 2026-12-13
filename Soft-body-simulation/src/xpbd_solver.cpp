
#include "soft_body/xpbd_solver.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace soft_body {

void XPBDSolver::predict_positions(double dt) {
    const Vec3 gravity_dt = gravity * dt;

    for (auto& p : particles) {
        p.previous_position = p.position;

        if (p.inverse_mass == 0.0)
            continue;

        p.velocity = p.velocity + gravity_dt;
        p.position = p.position + p.velocity * dt;
    }
}

void XPBDSolver::solve_distance_constraints(double dt) {
    constexpr double epsilon = 1e-12;

    for (auto& c : distance_constraints) {
        if (c.particle_a >= particles.size() ||
            c.particle_b >= particles.size()) {
            throw std::out_of_range("Invalid particle index");
        }

        Particle& a = particles[c.particle_a];
        Particle& b = particles[c.particle_b];

        Vec3 delta = a.position - b.position;
        double length = delta.length();

        if (length < epsilon)
            continue;

        double C = length - c.rest_length;

        Vec3 gradient = delta / length;

        double w = a.inverse_mass + b.inverse_mass;

        double alpha = c.compliance / (dt * dt);
        // Macklin et al. 2016 constraint damping: only the relative motion along
        // the constraint gradient is damped, rigid motion is unaffected.
        const double gamma = c.compliance * c.damping / dt;
        const double rate = gradient.dot(
            (a.position - a.previous_position) - (b.position - b.previous_position));

        double denominator = (1.0 + gamma) * w + alpha;

        if (denominator < epsilon)
            continue;

        double delta_lambda =
            (-C - alpha * c.lambda - gamma * rate) / denominator;

        c.lambda += delta_lambda;

        a.position = a.position
                   + gradient * (a.inverse_mass * delta_lambda);

        b.position = b.position
                   - gradient * (b.inverse_mass * delta_lambda);
    }
}



void XPBDSolver::solve_volume_constraints(double dt) {
    constexpr double epsilon = 1e-12;
    constexpr double inv_six = 1.0 / 6.0;
    const double inv_dt2 = 1.0 / (dt * dt);

    for (auto& c : volume_constraints) {
        if (c.particle_a >= particles.size() ||
            c.particle_b >= particles.size() ||
            c.particle_c >= particles.size() ||
            c.particle_d >= particles.size()) {
            throw std::out_of_range("Invalid particle index");
        }

        Particle& p0 = particles[c.particle_a];
        Particle& p1 = particles[c.particle_b];
        Particle& p2 = particles[c.particle_c];
        Particle& p3 = particles[c.particle_d];

        Vec3 e1 = p1.position - p0.position;
        Vec3 e2 = p2.position - p0.position;
        Vec3 e3 = p3.position - p0.position;

        const Vec3 cross23 = e2.cross(e3);

        double volume = e1.dot(cross23) * inv_six;
        double C = volume - c.rest_volume;

        Vec3 g1 = cross23 * inv_six;
        Vec3 g2 = e3.cross(e1) * inv_six;
        Vec3 g3 = e1.cross(e2) * inv_six;
        Vec3 g0 = (g1 + g2 + g3) * (-1.0);

        double w0 = p0.inverse_mass;
        double w1 = p1.inverse_mass;
        double w2 = p2.inverse_mass;
        double w3 = p3.inverse_mass;

        double sum =
            w0 * g0.dot(g0) +
            w1 * g1.dot(g1) +
            w2 * g2.dot(g2) +
            w3 * g3.dot(g3);

        double alpha = c.compliance * inv_dt2;
        double denominator = sum + alpha;

        if (denominator < epsilon)
            continue;

        double delta_lambda =
            (-C - alpha * c.lambda) / denominator;

        c.lambda += delta_lambda;

        p0.position = p0.position + g0 * (w0 * delta_lambda);
        p1.position = p1.position + g1 * (w1 * delta_lambda);
        p2.position = p2.position + g2 * (w2 * delta_lambda);
        p3.position = p3.position + g3 * (w3 * delta_lambda);
    }
}

void XPBDSolver::solve_surface_volume_constraints(double dt) {
    constexpr double epsilon = 1e-12;
    constexpr double inv_six = 1.0 / 6.0;
    const double inv_dt = 1.0 / dt;
    const double inv_dt2 = 1.0 / (dt * dt);

    for (auto& constraint : surface_volume_constraints) {
        if (constraint.triangle_indices.size() % 3 != 0)
            throw std::invalid_argument("Surface volume indices must form triangles");

        if (constraint.gradient_scratch.size() != particles.size())
            constraint.gradient_scratch.resize(particles.size());
        std::fill(constraint.gradient_scratch.begin(),
                  constraint.gradient_scratch.end(), Vec3{});
        auto& gradients = constraint.gradient_scratch;
        double volume = 0.0;
        for (std::size_t i = 0; i < constraint.triangle_indices.size(); i += 3) {
            const std::size_t ia = constraint.triangle_indices[i];
            const std::size_t ib = constraint.triangle_indices[i + 1];
            const std::size_t ic = constraint.triangle_indices[i + 2];
            if (ia >= particles.size() || ib >= particles.size() || ic >= particles.size())
                throw std::out_of_range("Invalid surface volume particle index");

            const Vec3& a = particles[ia].position;
            const Vec3& b = particles[ib].position;
            const Vec3& c = particles[ic].position;
            const Vec3 cross_bc = b.cross(c);

            volume += a.dot(cross_bc) * inv_six;
            gradients[ia] = gradients[ia] + cross_bc * inv_six;
            gradients[ib] = gradients[ib] + c.cross(a) * inv_six;
            gradients[ic] = gradients[ic] + a.cross(b) * inv_six;
        }

        const double C = volume - constraint.rest_scale * constraint.rest_volume;

        const double alpha = constraint.compliance * inv_dt2;
        const double gamma = constraint.compliance * constraint.damping * inv_dt;

        double weighted_gradient_length_squared = 0.0;
        double rate = 0.0; // grad C . (x - x_prev)
        for (std::size_t i = 0; i < particles.size(); ++i) {
            const double inverse_mass = particles[i].inverse_mass;
            weighted_gradient_length_squared +=
                inverse_mass * gradients[i].dot(gradients[i]);

            if (gamma != 0.0) {
                rate += gradients[i].dot(
                    particles[i].position - particles[i].previous_position);
            }
        }

        const double denominator = (1.0 + gamma) * weighted_gradient_length_squared + alpha;
        if (denominator < epsilon)
            continue;

        const double delta_lambda =
            (-C - alpha * constraint.lambda - gamma * rate) / denominator;
        constraint.lambda += delta_lambda;

        for (std::size_t i = 0; i < particles.size(); ++i) {
            particles[i].position =
                particles[i].position +
                gradients[i] * (particles[i].inverse_mass * delta_lambda);
        }
    }
}


void XPBDSolver::update_velocities(double dt) {
    const double inv_dt = 1.0 / dt;
    for (auto& p : particles) {
        if (p.inverse_mass == 0.0) {
            p.velocity = {0.0, 0.0, 0.0};
            continue;
        }

        p.velocity = (p.position - p.previous_position) * inv_dt;
    }
}


void XPBDSolver::step(double dt) {
    if (!std::isfinite(dt) || dt <= 0.0) {
        throw std::invalid_argument(
            "Time step must be positive and finite"
        );
    }

    for (auto& c : distance_constraints) {
        c.lambda = 0.0;
    }

    for (auto& c : volume_constraints) {
        c.lambda = 0.0;
    }
    for (auto& c : surface_volume_constraints) {
        c.lambda = 0.0;
    }

    predict_positions(dt);

    for (int i = 0; i < solver_iterations; ++i) {
        solve_distance_constraints(dt);
        solve_volume_constraints(dt);
        solve_surface_volume_constraints(dt);
    }

    update_velocities(dt);
}


} // namespace soft_body
