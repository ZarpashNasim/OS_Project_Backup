// =============================================================================
// artifacts.h — Global artifact resource management and deadlock detection
// =============================================================================
// Implements Section 7 of the project statement:
//   * Two predefined exclusive artifacts: Solar Core and Lunar Blade
//   * Eclipse Relic introduced dynamically at runtime
//   * Global resource table protected by gs->artifact_mutex
//   * Mandatory background deadlock-detection thread
//   * Force-release on deadlock detection (victim selection: lower entity id)
//
// Locking model:
//   "Locking" an artifact is a logical claim, not a blocking mutex acquire.
//   The function tries to mark the artifact as HELD by the requesting entity.
//   If it's already held by someone else, the caller is recorded as the
//   waiter and the function returns ART_LOCK_BLOCKED. The CALLER decides
//   what to do (try again later, give up, etc.). This matches the textbook
//   resource-allocation model and is what makes deadlocks possible.
//
// Threading:
//   * artifact_try_lock / artifact_release / artifact_introduce_eclipse
//     are safe to call from any process / any thread. They internally lock
//     gs->artifact_mutex.
//   * The deadlock detector runs as a single pthread inside the Arbiter.
//     deadlock_detector_start() spawns it; deadlock_detector_stop() asks
//     it to exit and joins it.
// =============================================================================

#ifndef CHRONO_RIFT_ARTIFACTS_H
#define CHRONO_RIFT_ARTIFACTS_H

#include "shared.h"

// Result of artifact_try_lock.
enum ArtifactLockResult {
    ART_LOCK_OK         = 0,   // entity now holds the artifact
    ART_LOCK_BLOCKED    = 1,   // someone else holds it; caller is now waiter
    ART_LOCK_ABSENT     = 2,   // artifact not yet introduced (Eclipse Relic)
    ART_LOCK_INVALID    = 3,   // bad artifact_idx
    ART_LOCK_ALREADY_OWN= 4    // caller already holds it (no-op success)
};

// Try to acquire a logical lock on artifact_idx for entity_id.
// Holds gs->artifact_mutex internally for the duration of the operation.
ArtifactLockResult artifact_try_lock(GameState* gs, int artifact_idx, int entity_id);

// Release a held artifact. If the entity does not hold the artifact (e.g.
// the deadlock detector force-released it earlier), this is a no-op.
// Returns true if the entity actually held it before this call.
bool artifact_release(GameState* gs, int artifact_idx, int entity_id);

// Release ALL artifacts currently held by an entity. Used when an entity
// dies — its locks must not persist. Returns the number of artifacts freed.
int artifact_release_all_for(GameState* gs, int entity_id);

// Introduce the Eclipse Relic: change its state from ABSENT to FREE.
// Called from action handling when a character "picks up" the relic.
// Idempotent: calling more than once is safe.
void artifact_introduce_eclipse(GameState* gs);

// Check whether an entity currently holds an artifact (without locking).
// Reads the table under gs->artifact_mutex internally.
bool artifact_is_held_by(GameState* gs, int artifact_idx, int entity_id);

// Convenience: does this entity hold BOTH Solar Core and Lunar Blade?
// Used for the Ultimate Ability eligibility check (Sections 7, 8, 10).
bool artifact_holds_solar_and_lunar(GameState* gs, int entity_id);

// =============================================================================
// Deadlock detection
// =============================================================================
//
// The detector is a pthread spawned in the Arbiter. It periodically:
//   1. Locks gs->artifact_mutex.
//   2. Builds the wait-for graph from the table.
//   3. Runs cycle detection.
//   4. If a cycle is found, picks a victim (smallest entity id in the cycle
//      with a deterministic tie-break) and force-releases one of its locks
//      to break the cycle.
//   5. Unlocks gs->artifact_mutex.
//   6. Sleeps for DEADLOCK_DETECTION_INTERVAL_MS.
//
// Section 7 of the spec mandates this thread; not having it = mark deduction.

#define DEADLOCK_DETECTION_INTERVAL_MS 250  // four checks per second

// Control block owned by the Arbiter. Lives in arbiter-local memory (not
// shared memory) — only the Arbiter ever uses it.
struct DeadlockDetector {
    pthread_t thread;
    volatile bool running;   // arbiter-local, no shared-memory concerns
    GameState* gs;           // pointer to shared state
};

// Spawn the deadlock detector thread. Returns 0 on success.
int  deadlock_detector_start(DeadlockDetector* det, GameState* gs);

// Ask the detector to exit and join the thread. Safe to call multiple times.
void deadlock_detector_stop(DeadlockDetector* det);

#endif // CHRONO_RIFT_ARTIFACTS_H
