// =============================================================================
// artifacts.cpp — Artifact locking and deadlock detection
// =============================================================================
// Implements the public API declared in artifacts.h.
//
// Threading correctness:
//   Every public function that touches gs->artifacts[] holds gs->artifact_mutex
//   for the duration of the operation. The deadlock detector also holds this
//   mutex while inspecting and force-releasing.
//
// Mutex robustness:
//   The mutexes were initialized with PTHREAD_MUTEX_ROBUST in shm_create().
//   If a process dies holding the mutex, the next acquirer gets EOWNERDEAD;
//   we recover by calling pthread_mutex_consistent and proceeding.
// =============================================================================

#include "artifacts.h"
#include <pthread.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

// -----------------------------------------------------------------------------
// Internal: lock a robust mutex with EOWNERDEAD recovery.
// Returns 0 on success, errno-style nonzero on hard failure.
// -----------------------------------------------------------------------------
static int robust_lock(pthread_mutex_t* m)
{
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(m);
        return 0;
    }
    return rc;
}

// =============================================================================
// Public API
// =============================================================================

ArtifactLockResult artifact_try_lock(GameState* gs, int artifact_idx, int entity_id)
{
    if (!gs) return ART_LOCK_INVALID;
    if (artifact_idx < 0 || artifact_idx >= ART_COUNT) return ART_LOCK_INVALID;
    if (entity_id < 0 || entity_id >= MAX_ENTITIES)    return ART_LOCK_INVALID;

    if (robust_lock(&gs->artifact_mutex) != 0) return ART_LOCK_INVALID;

    ArtifactRecord& a = gs->artifacts[artifact_idx];
    ArtifactLockResult result;

    switch (a.state) {
        case ARTIFACT_ABSENT:
            // Eclipse Relic before its introduction.
            result = ART_LOCK_ABSENT;
            break;

        case ARTIFACT_FREE:
            // Take it.
            a.state     = ARTIFACT_HELD;
            a.holder_id = entity_id;
            a.waiter_id = -1;
            result      = ART_LOCK_OK;
            break;

        case ARTIFACT_HELD:
            if (a.holder_id == entity_id) {
                // We already own it (someone called lock twice). Idempotent.
                result = ART_LOCK_ALREADY_OWN;
            } else {
                // Someone else holds it. Record us as the waiter so the
                // deadlock detector can see the wait-for edge.
                // If a different waiter was already there, we overwrite —
                // this is a simplification (one waiter per artifact). The
                // textbook deadlock case (2 processes, 2 resources, circular
                // wait) only ever needs one waiter slot per resource.
                a.waiter_id = entity_id;
                result = ART_LOCK_BLOCKED;
            }
            break;

        default:
            result = ART_LOCK_INVALID;
            break;
    }

    pthread_mutex_unlock(&gs->artifact_mutex);
    return result;
}

bool artifact_release(GameState* gs, int artifact_idx, int entity_id)
{
    if (!gs) return false;
    if (artifact_idx < 0 || artifact_idx >= ART_COUNT) return false;

    if (robust_lock(&gs->artifact_mutex) != 0) return false;

    ArtifactRecord& a = gs->artifacts[artifact_idx];
    bool was_held = (a.state == ARTIFACT_HELD && a.holder_id == entity_id);

    if (was_held) {
        a.state     = ARTIFACT_FREE;
        a.holder_id = -1;
        // Clear the waiter too — they'll re-register on their next try.
        a.waiter_id = -1;
    }

    pthread_mutex_unlock(&gs->artifact_mutex);
    return was_held;
}

int artifact_release_all_for(GameState* gs, int entity_id)
{
    if (!gs) return 0;

    if (robust_lock(&gs->artifact_mutex) != 0) return 0;

    int freed = 0;
    for (int i = 0; i < ART_COUNT; ++i) {
        ArtifactRecord& a = gs->artifacts[i];
        if (a.state == ARTIFACT_HELD && a.holder_id == entity_id) {
            a.state     = ARTIFACT_FREE;
            a.holder_id = -1;
            freed++;
        }
        // Also clear if we were waiting on it.
        if (a.waiter_id == entity_id) a.waiter_id = -1;
    }

    pthread_mutex_unlock(&gs->artifact_mutex);
    return freed;
}

void artifact_introduce_eclipse(GameState* gs)
{
    if (!gs) return;

    if (robust_lock(&gs->artifact_mutex) != 0) return;

    ArtifactRecord& a = gs->artifacts[ART_ECLIPSE_RELIC];
    if (a.state == ARTIFACT_ABSENT) {
        a.state     = ARTIFACT_FREE;
        a.holder_id = -1;
        a.waiter_id = -1;
        gs->eclipse_relic_introduced = true;
    }

    pthread_mutex_unlock(&gs->artifact_mutex);
}

bool artifact_is_held_by(GameState* gs, int artifact_idx, int entity_id)
{
    if (!gs) return false;
    if (artifact_idx < 0 || artifact_idx >= ART_COUNT) return false;

    if (robust_lock(&gs->artifact_mutex) != 0) return false;

    const ArtifactRecord& a = gs->artifacts[artifact_idx];
    bool held = (a.state == ARTIFACT_HELD && a.holder_id == entity_id);

    pthread_mutex_unlock(&gs->artifact_mutex);
    return held;
}

bool artifact_holds_solar_and_lunar(GameState* gs, int entity_id)
{
    if (!gs) return false;

    if (robust_lock(&gs->artifact_mutex) != 0) return false;

    const ArtifactRecord& s = gs->artifacts[ART_SOLAR_CORE];
    const ArtifactRecord& l = gs->artifacts[ART_LUNAR_BLADE];
    bool both = (s.state == ARTIFACT_HELD && s.holder_id == entity_id) &&
                (l.state == ARTIFACT_HELD && l.holder_id == entity_id);

    pthread_mutex_unlock(&gs->artifact_mutex);
    return both;
}

// =============================================================================
// Deadlock detection
// =============================================================================

// Build the wait-for graph from the artifact table and look for a cycle.
// Caller must hold gs->artifact_mutex.
//
// The graph has at most ART_COUNT (=3) edges. Each edge waiter -> holder.
// We search via DFS from each node.
//
// Returns true if a cycle was found. Writes the victim entity id and the
// artifact to release in *victim_out and *art_out.
//
// Victim selection rule:
//   Among entities involved in the cycle, pick the one with the smallest
//   entity id (deterministic). Force-release any one artifact that entity
//   holds and is part of the cycle.
static bool find_deadlock_and_pick_victim(GameState* gs,
                                          int* victim_out, int* art_out)
{
    // Collect edges: edges[i] = (from_entity, to_entity, artifact_idx)
    struct Edge { int from; int to; int via_artifact; };
    Edge edges[ART_COUNT];
    int  ecount = 0;

    for (int i = 0; i < ART_COUNT; ++i) {
        const ArtifactRecord& a = gs->artifacts[i];
        if (a.state == ARTIFACT_HELD && a.waiter_id != -1) {
            // The waiter is waiting for the holder of this artifact.
            edges[ecount].from         = a.waiter_id;
            edges[ecount].to           = a.holder_id;
            edges[ecount].via_artifact = i;
            ecount++;
        }
    }

    if (ecount < 2) return false;   // need at least 2 edges for a cycle

    // Cycle detection via DFS. With at most 3 edges and MAX_ENTITIES nodes
    // we do this in the simplest possible way: from each starting node,
    // follow the unique outgoing edge (each entity has at most one wait,
    // because each entity is at most one waiter). If we revisit our start
    // node, we have a cycle.
    //
    // Actually with our simplified one-waiter-per-artifact model an entity
    // can appear as waiter on multiple artifacts. So we walk all edges
    // from the current node. We use a visited array per traversal.

    bool visited[MAX_ENTITIES];

    for (int start_e = 0; start_e < ecount; ++start_e) {
        int start_node = edges[start_e].from;

        memset(visited, 0, sizeof(visited));
        visited[start_node] = true;
        int current = edges[start_e].to;

        // Follow up to ecount hops; if we land on start_node, cycle found.
        for (int hop = 0; hop < ecount; ++hop) {
            if (current == start_node) {
                // Cycle confirmed. Pick smallest entity id in the cycle as
                // victim, then force-release the artifact via which it is
                // waited upon (or any one it holds in this cycle — we pick
                // the artifact along the back-edge for symmetry).
                //
                // Walk the cycle again to identify all participants.
                int min_entity = start_node;
                int victim_artifact = edges[start_e].via_artifact;

                // Walk the cycle: follow edges starting from start_node.
                int cur = start_node;
                for (int h = 0; h < ecount + 1; ++h) {
                    // find outgoing edge from cur
                    int nxt = -1, art = -1;
                    for (int j = 0; j < ecount; ++j) {
                        if (edges[j].from == cur) {
                            nxt = edges[j].to;
                            art = edges[j].via_artifact;
                            break;
                        }
                    }
                    if (nxt == -1) break;
                    if (cur < min_entity) {
                        min_entity = cur;
                        victim_artifact = art;
                    }
                    cur = nxt;
                    if (cur == start_node) break;
                }

                // We want the victim to RELEASE an artifact it HOLDS.
                // victim_artifact is the artifact via which the cycle
                // proceeds out of min_entity — but min_entity is the WAITER
                // on that one. We need an artifact min_entity HOLDS.
                //
                // Find an artifact whose holder == min_entity in the cycle.
                int hold_art = -1;
                for (int j = 0; j < ecount; ++j) {
                    if (edges[j].to == min_entity) {
                        hold_art = edges[j].via_artifact;
                        break;
                    }
                }
                if (hold_art == -1) hold_art = victim_artifact;

                if (victim_out) *victim_out = min_entity;
                if (art_out)    *art_out    = hold_art;
                return true;
            }

            // Find outgoing edge from current.
            int next = -1;
            for (int j = 0; j < ecount; ++j) {
                if (edges[j].from == current) {
                    next = edges[j].to;
                    break;
                }
            }
            if (next == -1) break;
            if (visited[current]) {
                // Cycle exists but doesn't include start_node. Continue with
                // the next start_e (it'll find its own cycle eventually).
                break;
            }
            visited[current] = true;
            current = next;
        }
    }

    return false;
}

// Force-release a specific artifact from a specific holder. Caller must
// already hold gs->artifact_mutex. Used by the detector.
static void force_release_locked(GameState* gs, int artifact_idx, int holder_id)
{
    if (artifact_idx < 0 || artifact_idx >= ART_COUNT) return;
    ArtifactRecord& a = gs->artifacts[artifact_idx];
    if (a.state == ARTIFACT_HELD && a.holder_id == holder_id) {
        a.state     = ARTIFACT_FREE;
        a.holder_id = -1;
        a.waiter_id = -1;
    }
}

// The detector thread function. Wakes every DEADLOCK_DETECTION_INTERVAL_MS,
// scans the artifact table, breaks any cycle it finds.
static void* deadlock_detector_main(void* arg)
{
    DeadlockDetector* det = static_cast<DeadlockDetector*>(arg);
    if (!det || !det->gs) return NULL;
    GameState* gs = det->gs;

    while (det->running) {
        if (gs->status != GAME_RUNNING) break;

        if (robust_lock(&gs->artifact_mutex) == 0) {
            int victim = -1, art = -1;
            if (find_deadlock_and_pick_victim(gs, &victim, &art)) {
                // Found a cycle: force-release.
                int holder = gs->artifacts[art].holder_id;
                force_release_locked(gs, art, holder);
                pthread_mutex_unlock(&gs->artifact_mutex);

                // Log outside the artifact lock to keep contention low.
                log_action(gs, "[DEADLOCK] entity %d forced to release %s",
                           victim, artifact_name(art));
            } else {
                pthread_mutex_unlock(&gs->artifact_mutex);
            }
        }

        // Sleep for the configured interval.
        struct timespec ts;
        ts.tv_sec  = DEADLOCK_DETECTION_INTERVAL_MS / 1000;
        ts.tv_nsec = (DEADLOCK_DETECTION_INTERVAL_MS % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }

    return NULL;
}

int deadlock_detector_start(DeadlockDetector* det, GameState* gs)
{
    if (!det || !gs) return -1;
    det->gs      = gs;
    det->running = true;
    int rc = pthread_create(&det->thread, NULL, deadlock_detector_main, det);
    if (rc != 0) {
        det->running = false;
        return rc;
    }
    return 0;
}

void deadlock_detector_stop(DeadlockDetector* det)
{
    if (!det) return;
    if (!det->running) return;
    det->running = false;
    pthread_join(det->thread, NULL);
}
