#pragma once
#define NOMINMAX
#include "../LiteOnMeasurementWorkflow.h"

// The simulated drive completes each command synchronously. Include the
// reader with the same test clock in both translation units, including
// its beta control checks. Leave all production waits unchanged.
inline void SimulatedCl9pWait(DWORD) {}
#define Sleep SimulatedCl9pWait
#include "../Cl9pJitter.h"
#undef Sleep
