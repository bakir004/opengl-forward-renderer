#pragma once

#include "physics/SoftBodyAdapter.h"

namespace soft_body::benchmark {

struct PhaseTimings {
    double prediction_ms = 0.0;
    double contacts_ms = 0.0;
    double distance_constraints_ms = 0.0;
    double surface_volume_constraints_ms = 0.0;
    double velocity_update_ms = 0.0;
};

void enable_phase_timings(SoftWorld* world, bool enabled);
PhaseTimings get_phase_timings(const SoftWorld* world);

} // namespace soft_body::benchmark
