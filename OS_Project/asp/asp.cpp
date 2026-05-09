// =============================================================================
// asp.cpp — Automated Strategic Process (ASP)
// =============================================================================
// Section 2 / 10 of the project statement:
//
//   * One pthread per enemy entity. Threads run concurrently. Sequential
//     handling of multiple enemies in a single thread is explicitly
//     prohibited by the spec — every NPC gets its own dedicated thread.
//
//   * Each enemy thread:
//       1. Blocks on its turn_ready semaphore.
//       2. Wakes when the Arbiter says "your turn".
//       3. Decides between Attack (Strike) and Skip per Section 10.
//       4. Writes pending_action into shared memory and posts
//          action_submitted.
//       5. Repeats until the enemy dies or the game ends.
//
//   * SIGUSR1 stun handler installed at process scope. The signal handler
//     calls nanosleep for STUN_DURATION_SEC (Section 5). The thread
//     receiving the signal — whichever one is currently active — gets
//     blocked for exactly 3 seconds without flag-checking.
//
//   * SIGSTOP / SIGCONT from the Arbiter freeze and resume the entire
//     process during the Ultimate Ability window (Section 8). These
//     require no code on our side — the kernel handles them.
//
// Build: g++ asp.cpp shared.cpp -lpthread -lrt -o asp
// =============================================================================

#include "shared.h"

#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

// -----------------------------------------------------------------------------
// Process-global state
// -----------------------------------------------------------------------------
//
// Shared between the main process function and every enemy thread.
// `gs` is a pointer into the mmap'd shared region.
// `enemy_threads[]` holds the pthread_t for each enemy slot, used at
// shutdown to join them. Only the entries with `entity.kind == KIND_ENEMY`
// are populated.
// `running` is a process-local stop flag, separate from gs->status, so we
// can shut threads down without touching shared memory.

static GameState* g_gs = NULL;
static pthread_t  g_enemy_threads[MAX_ENTITIES];
static bool       g_thread_started[MAX_ENTITIES];
static volatile bool g_running = true;

// -----------------------------------------------------------------------------
// Robust mutex lock with EOWNERDEAD recovery
// -----------------------------------------------------------------------------

static int robust_lock(pthread_mutex_t* m)
{
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) { pthread_mutex_consistent(m); return 0; }
    return rc;
}

// -----------------------------------------------------------------------------
// SIGUSR1 stun handler (Section 5)
// -----------------------------------------------------------------------------
//
// The actor calls kill(asp_pid, SIGUSR1) after setting
//   entities[target].stunned = true and stun_started_at = now()
// in shared memory. The kernel routes the signal to whichever ASP thread is
// currently runnable and not blocking SIGUSR1 — typically the active enemy
// thread, since it's the one doing work.
//
// We sleep for exactly STUN_DURATION_SEC seconds via nanosleep, then return.
// The thread resumes from the exact instruction it was interrupted at.
//
// This handler is async-signal-safe: nanosleep is on the POSIX async-safe
// list. We do NOT acquire any mutexes or call printf — neither would be safe.

static void sigusr1_handler(int /*sig*/)
{
    struct timespec ts;
    ts.tv_sec  = STUN_DURATION_SEC;
    ts.tv_nsec = 0;
    // Loop on EINTR — another signal could interrupt our sleep.
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { /* resume */ }
}

// SIGTERM handler — graceful shutdown. The arbiter doesn't normally send
// SIGTERM to ASP, but shells and process supervisors might. Setting
// g_running=false lets the main thread join the enemy threads cleanly.

static void sigterm_handler(int /*sig*/)
{
    g_running = false;
    if (g_gs) {
        // Wake every enemy thread so they can exit. Do not call non-async-
        // safe functions here. sem_post is async-signal-safe.
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            sem_post(&g_gs->entities[i].turn_ready);
        }
    }
}

static void install_signal_handlers()
{
    struct sigaction sa;

    // SIGUSR1 — stun. Use SA_RESTART so other syscalls in the active thread
    // resume after the handler returns (we want exactly the "resume where
    // interrupted" semantics from Section 5).
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);

    // SIGTERM — clean shutdown.
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigterm_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);

    // SIGINT — Ctrl+C. Treat like SIGTERM.
    sigaction(SIGINT, &sa, NULL);

    // We do NOT install handlers for SIGSTOP / SIGCONT. SIGSTOP cannot be
    // caught (kernel-enforced); SIGCONT is delivered automatically when the
    // process is resumed. The Ultimate Ability pause (Section 8) relies on
    // this kernel behavior — when the Arbiter sends SIGSTOP we freeze
    // entirely; when it sends SIGCONT we wake up.
}

// -----------------------------------------------------------------------------
// AI: pick a target player at random from the alive ones
// -----------------------------------------------------------------------------
// Returns an entity id in [0, MAX_ENTITIES) or -1 if no players are alive.

static int pick_random_alive_player(GameState* gs)
{
    // Snapshot under the lock so we don't see torn state.
    int candidates[MAX_PLAYERS];
    int n = 0;

    if (robust_lock(&gs->state_mutex) != 0) return -1;
    for (int i = 0; i < MAX_ENTITIES && n < MAX_PLAYERS; ++i) {
        const Entity& e = gs->entities[i];
        if (e.kind == KIND_PLAYER && e.alive) candidates[n++] = i;
    }
    pthread_mutex_unlock(&gs->state_mutex);

    if (n == 0) return -1;
    return candidates[rand() % n];
}

// -----------------------------------------------------------------------------
// AI: decide what action this enemy will take this turn
// -----------------------------------------------------------------------------
// Section 10 says enemies have only two actions: Attack (Strike) and Skip.
// Plus a third implicit action from Section 6: pickup a dropped weapon if
// the player declined.
//
// Strategy:
//   1. If a weapon is currently dropped on the field, pick it up (Section 6
//      says "an enemy is guaranteed to pick it up" once the player declines).
//   2. Otherwise, ~90% chance Strike a random alive player, ~10% Skip.
//
// Caller does NOT hold any mutex. We acquire briefly to read the dropped flag.

struct AIDecision {
    ActionType action;
    int        target_id;
};

static AIDecision decide_action(GameState* gs)
{
    AIDecision d;
    d.action    = ACT_SKIP;
    d.target_id = -1;

    bool weapon_avail = false;
    if (robust_lock(&gs->state_mutex) == 0) {
        weapon_avail = gs->weapon_dropped;
        pthread_mutex_unlock(&gs->state_mutex);
    }

    if (weapon_avail) {
        d.action = ACT_PICKUP_WEAPON;
        return d;
    }

    int target = pick_random_alive_player(gs);
    if (target < 0) {
        // No players alive — game is about to end. Skip is harmless.
        d.action = ACT_SKIP;
        return d;
    }

    // 90% Strike, 10% Skip. Random fluctuation makes the game feel alive.
    if ((rand() % 10) < 9) {
        d.action    = ACT_ATTACK_STRIKE;
        d.target_id = target;
    } else {
        d.action = ACT_SKIP;
    }
    return d;
}

// -----------------------------------------------------------------------------
// Per-enemy thread function
// -----------------------------------------------------------------------------
// Takes the entity id as the argument (cast to void*).

static void* enemy_thread_main(void* arg)
{
    int entity_id = (int)(intptr_t)arg;
    GameState* gs = g_gs;
    if (!gs) return NULL;

    // Stamp our pid into the entity record. The actor uses this for
    // kill(target_pid, SIGUSR1) when delivering stuns.
    if (robust_lock(&gs->state_mutex) == 0) {
        gs->entities[entity_id].pid = getpid();
        pthread_mutex_unlock(&gs->state_mutex);
    }

    while (g_running) {
        // Block until the Arbiter posts our turn_ready semaphore.
        // We use sem_wait (not sem_timedwait) — there's no NPC-side timeout,
        // since the Arbiter handles its own 3-second NPC turn timeout
        // (Section 8). If the Arbiter never posts (game ended), shutdown
        // sends a wakeup post via sigterm_handler.
        int rc;
        do {
            rc = sem_wait(&gs->entities[entity_id].turn_ready);
        } while (rc == -1 && errno == EINTR);

        if (!g_running)             break;
        if (gs->status != GAME_RUNNING) break;

        // Re-check our entity state. We may have died while waiting.
        bool still_alive = false;
        if (robust_lock(&gs->state_mutex) == 0) {
            still_alive = gs->entities[entity_id].alive;
            pthread_mutex_unlock(&gs->state_mutex);
        }
        if (!still_alive) break;

        // ---- Decide action ----
        AIDecision d = decide_action(gs);

        // ---- Write pending fields and post action_submitted ----
        if (robust_lock(&gs->state_mutex) == 0) {
            Entity& e = gs->entities[entity_id];
            e.pending_action      = d.action;
            e.pending_target_id   = d.target_id;
            e.pending_weapon_idx  = -1;
            e.pending_artifact    = -1;
            pthread_mutex_unlock(&gs->state_mutex);
        }
        sem_post(&gs->entities[entity_id].action_submitted);
    }

    return NULL;
}

// -----------------------------------------------------------------------------
// Spawn one thread per enemy slot (kind == KIND_ENEMY)
// -----------------------------------------------------------------------------

static int spawn_enemy_threads()
{
    int spawned = 0;
    for (int i = 0; i < MAX_ENTITIES; ++i) g_thread_started[i] = false;

    if (robust_lock(&g_gs->state_mutex) != 0) return -1;
    int snapshot_kind[MAX_ENTITIES];
    bool snapshot_alive[MAX_ENTITIES];
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        snapshot_kind[i]  = g_gs->entities[i].kind;
        snapshot_alive[i] = g_gs->entities[i].alive;
    }
    pthread_mutex_unlock(&g_gs->state_mutex);

    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (snapshot_kind[i] != KIND_ENEMY) continue;
        if (!snapshot_alive[i])             continue;
        int rc = pthread_create(&g_enemy_threads[i], NULL,
                                enemy_thread_main, (void*)(intptr_t)i);
        if (rc == 0) {
            g_thread_started[i] = true;
            spawned++;
        } else {
            fprintf(stderr, "[asp] pthread_create failed for entity %d: %s\n",
                    i, strerror(rc));
        }
    }
    return spawned;
}

static void join_enemy_threads()
{
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (g_thread_started[i]) {
            // Wake the thread in case it's blocked on its turn_ready semaphore.
            sem_post(&g_gs->entities[i].turn_ready);
        }
    }
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (g_thread_started[i]) {
            pthread_join(g_enemy_threads[i], NULL);
            g_thread_started[i] = false;
        }
    }
}

// =============================================================================
// main
// =============================================================================

int main()
{
    // Attach to the Arbiter's shared memory segment.
    g_gs = shm_attach();
    if (!g_gs) {
        fprintf(stderr, "[asp] could not attach to shared memory; is the arbiter running?\n");
        return 1;
    }

    install_signal_handlers();

    // Stamp our pid so the arbiter knows where to send signals.
    if (robust_lock(&g_gs->state_mutex) == 0) {
        g_gs->asp_pid = getpid();
        pthread_mutex_unlock(&g_gs->state_mutex);
    }

    log_action(g_gs, "[ASP] attached, pid=%d", (int)getpid());

    // Wait until the Arbiter has finished initializing all enemies.
    // The Arbiter signals readiness by setting num_enemies > 0 AND placing
    // KIND_ENEMY into entity slots. We poll with backoff.
    for (int waits = 0; waits < 100; ++waits) {
        bool ready = false;
        if (robust_lock(&g_gs->state_mutex) == 0) {
            ready = (g_gs->num_enemies > 0);
            pthread_mutex_unlock(&g_gs->state_mutex);
        }
        if (ready) break;
        if (g_gs->status != GAME_RUNNING) break;
        usleep(100 * 1000);   // 100 ms
    }

    if (g_gs->status != GAME_RUNNING) {
        log_action(g_gs, "[ASP] game already ended at startup, exiting");
        shm_detach(g_gs);
        return 0;
    }

    // Seed our local rand() from the roll number so AI decisions are
    // deterministic per run.
    srand((unsigned)g_gs->roll_seed ^ (unsigned)getpid());

    int n = spawn_enemy_threads();
    log_action(g_gs, "[ASP] spawned %d enemy thread(s)", n);

    if (n == 0) {
        log_action(g_gs, "[ASP] no enemies to manage, exiting");
        shm_detach(g_gs);
        return 0;
    }

    // Main thread idles until the game ends. We wake periodically to check
    // status. We don't busy-loop — sleep 200ms at a time.
    while (g_running) {
        if (g_gs->status != GAME_RUNNING) break;
        usleep(200 * 1000);
    }

    log_action(g_gs, "[ASP] shutdown begun");
    g_running = false;
    join_enemy_threads();
    log_action(g_gs, "[ASP] all enemy threads joined, exiting cleanly");

    shm_detach(g_gs);
    return 0;
}
