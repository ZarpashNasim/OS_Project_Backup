// =============================================================================
// scheduler.cpp — Temporal scheduler implementation
// =============================================================================
// The scheduler runs on a single dedicated pthread inside the Arbiter.
//
// Loop structure:
//   while (running && status == GAME_RUNNING):
//     sleep 1 second
//     clear_expired_stuns()        — Section 5: stun ends after 3s
//     tick_stamina()               — Section 3: stamina += speed per second
//     winner = pick_winner()       — first to fill (lowest id tiebreak)
//     if winner != -1:
//       dispatch_turn(winner)      — sem_post turn_ready, sem_timedwait,
//                                    apply_action, log
// =============================================================================

#include "scheduler.h"
#include "actions.h"

#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

// -----------------------------------------------------------------------------
// Internal helpers
// -----------------------------------------------------------------------------

static int robust_lock(pthread_mutex_t* m)
{
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) { pthread_mutex_consistent(m); return 0; }
    return rc;
}

// Return current wall-clock time in seconds (truncated). Used for stun
// expiration. We use time(NULL) to match what actions.cpp uses for
// stun_started_at.
static time_t now_seconds()
{
    return time(NULL);
}

// Sleep for one full second using nanosleep (POSIX, signal-safe). We deliberately
// avoid sleep() because it interacts with SIGALRM in unspecified ways.
static void sleep_one_second()
{
    struct timespec ts;
    ts.tv_sec  = 1;
    ts.tv_nsec = 0;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
        // restart on signal interruption — safe because nanosleep updates ts
        // with the unslept remainder.
    }
}

// -----------------------------------------------------------------------------
// Stamina tick: add speed to each alive entity's current stamina (Section 3)
// -----------------------------------------------------------------------------
// Caller does NOT hold state_mutex. We acquire it for the whole loop.

static void tick_stamina(GameState* gs)
{
    if (robust_lock(&gs->state_mutex) != 0) return;

    for (int i = 0; i < MAX_ENTITIES; ++i) {
        Entity& e = gs->entities[i];
        if (!e.alive) continue;
        if (e.stunned) continue;       // Section 5: stamina frozen during stun
        if (e.stamina < e.max_stamina) {
            e.stamina += e.speed;
            if (e.stamina > e.max_stamina) e.stamina = e.max_stamina;
        }
    }

    pthread_mutex_unlock(&gs->state_mutex);
}

// -----------------------------------------------------------------------------
// Stun expiration: clear stunned flag once stun_started_at + 3s <= now
// -----------------------------------------------------------------------------

static void clear_expired_stuns(GameState* gs)
{
    if (robust_lock(&gs->state_mutex) != 0) return;

    time_t t = now_seconds();
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        Entity& e = gs->entities[i];
        if (!e.alive) continue;
        if (!e.stunned) continue;
        if (t - e.stun_started_at >= STUN_DURATION_SEC) {
            e.stunned = false;
            log_action(gs, "Entity %d stun expired", i);
        }
    }

    pthread_mutex_unlock(&gs->state_mutex);
}

// -----------------------------------------------------------------------------
// Pick the next entity to act
// -----------------------------------------------------------------------------
// Rules:
//   * Must be alive
//   * Must NOT be stunned
//   * Stamina must be at max_stamina
//   * If ASP is paused (Ultimate window), skip NPCs
//   * Lowest entity id wins ties (deterministic)
//
// Returns -1 if no entity is eligible.

static int pick_winner(GameState* gs, bool asp_paused)
{
    int winner = -1;

    if (robust_lock(&gs->state_mutex) != 0) return -1;

    for (int i = 0; i < MAX_ENTITIES; ++i) {
        const Entity& e = gs->entities[i];
        if (!e.alive)                                continue;
        if (e.stunned)                               continue;
        if (e.stamina < e.max_stamina)               continue;
        if (asp_paused && e.kind == KIND_ENEMY)      continue;
        winner = i;
        break;
    }

    pthread_mutex_unlock(&gs->state_mutex);
    return winner;
}

// -----------------------------------------------------------------------------
// Dispatch a turn to the chosen entity
// -----------------------------------------------------------------------------
// Steps:
//   1. Set gs->active_entity_id = winner, turn_in_progress = true.
//   2. sem_post(entities[winner].turn_ready)  — wakes the owner thread.
//   3. sem_timedwait(entities[winner].action_submitted, timeout):
//        * 3 seconds for NPCs (Section 8 NPC turn timeout)
//        * indefinite for players (the human may take their time)
//   4. On timeout (NPC only): inject Skip into pending fields.
//   5. apply_action(gs, winner).
//   6. Clear active_entity_id.
//
// If apply_action reports ultimate_triggered or game_ended, return that
// info to the main loop via the *out parameters.

struct DispatchResult {
    bool ultimate_triggered;
    int  ultimate_attacker_id;
    bool game_ended;
    GameStatus end_status;
};

static DispatchResult dispatch_turn(GameState* gs, int winner)
{
    DispatchResult d;
    memset(&d, 0, sizeof(d));
    d.end_status = GAME_RUNNING;

    if (winner < 0 || winner >= MAX_ENTITIES) return d;

    EntityKind kind = KIND_NONE;
    pid_t      target_pid = 0;

    // ---- Step 1: set active entity and announce the turn -------------------
    if (robust_lock(&gs->state_mutex) == 0) {
        gs->active_entity_id  = winner;
        gs->turn_in_progress  = true;
        kind                  = gs->entities[winner].kind;
        target_pid            = gs->entities[winner].pid;
        // Drain any stale posts on action_submitted from a previous turn.
        // sem_trywait returns 0 if a post was consumed.
        while (sem_trywait(&gs->entities[winner].action_submitted) == 0) { /* drain */ }
        pthread_mutex_unlock(&gs->state_mutex);

        log_action(gs, "[TURN] entity %d (%s) acts (pid=%d)",
                   winner,
                   kind == KIND_PLAYER ? "PLAYER" :
                   kind == KIND_ENEMY  ? "ENEMY"  : "?",
                   (int)target_pid);
    }

    // ---- Step 2: post turn_ready -------------------------------------------
    sem_post(&gs->entities[winner].turn_ready);

    // ---- Step 3: wait for action_submitted (with NPC timeout) --------------
    bool timed_out = false;

    if (kind == KIND_ENEMY) {
        // Section 8: 3-second NPC timeout. If exceeded, action = Skip.
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += NPC_TURN_TIMEOUT_SEC;

        int rc;
        while ((rc = sem_timedwait(&gs->entities[winner].action_submitted, &ts)) == -1
               && errno == EINTR) {
            // restart on signal interruption
        }
        if (rc == -1 && errno == ETIMEDOUT) {
            timed_out = true;
        }
    } else {
        // Players have no timeout — they're humans. But we DO honor
        // game-status changes, so we sleep in 1-second increments and bail
        // if the status changes (e.g., player quits during a turn).
        while (gs->status == GAME_RUNNING) {
            int rc = sem_trywait(&gs->entities[winner].action_submitted);
            if (rc == 0) break;
            if (errno != EAGAIN) break;
            usleep(50 * 1000);   // 50 ms poll
        }
    }

    // ---- Step 4: handle NPC timeout — inject Skip --------------------------
    if (timed_out) {
        log_action(gs, "[TIMEOUT] NPC %d did not act in %ds, injecting Skip",
                   winner, NPC_TURN_TIMEOUT_SEC);
        if (robust_lock(&gs->state_mutex) == 0) {
            Entity& e = gs->entities[winner];
            e.pending_action      = ACT_SKIP;
            e.pending_target_id   = -1;
            e.pending_weapon_idx  = -1;
            e.pending_artifact    = -1;
            pthread_mutex_unlock(&gs->state_mutex);
        }
    }

    // ---- Step 5: apply the action ------------------------------------------
    ActionResult ar = apply_action(gs, winner);
    d.ultimate_triggered    = ar.ultimate_triggered;
    d.ultimate_attacker_id  = ar.ultimate_attacker_id;
    d.game_ended            = ar.game_ended;
    d.end_status            = ar.end_status;

    // ---- Step 6: clear active entity ---------------------------------------
    if (robust_lock(&gs->state_mutex) == 0) {
        gs->active_entity_id = -1;
        gs->turn_in_progress = false;
        pthread_mutex_unlock(&gs->state_mutex);
    }

    return d;
}

// -----------------------------------------------------------------------------
// Optional: write a "next arrival time" snapshot to the action log every few
// seconds. Helps with the Section 11 "Accuracy of Execution" evaluation.
// -----------------------------------------------------------------------------

static void log_arrival_snapshot(GameState* gs)
{
    if (robust_lock(&gs->state_mutex) != 0) return;

    char buf[ACTION_LOG_LINE_LEN];
    snprintf(buf, sizeof(buf), "[ARRIVAL] ");
    int len = (int)strlen(buf);

    for (int i = 0; i < MAX_ENTITIES && len < (int)sizeof(buf) - 16; ++i) {
        const Entity& e = gs->entities[i];
        if (!e.alive) continue;
        // Time to fill = ceil((max - cur) / speed) seconds
        int rem = e.max_stamina - e.stamina;
        int eta = (e.speed > 0) ? (rem + e.speed - 1) / e.speed : 0;
        int n = snprintf(buf + len, sizeof(buf) - len, "e%d:%ds ", i, eta);
        if (n < 0 || n >= (int)sizeof(buf) - len) break;
        len += n;
    }
    pthread_mutex_unlock(&gs->state_mutex);

    log_action(gs, "%s", buf);
}

// =============================================================================
// Main scheduler thread function
// =============================================================================

static void* scheduler_main(void* arg)
{
    Scheduler* sch = static_cast<Scheduler*>(arg);
    if (!sch || !sch->gs) return NULL;
    GameState* gs = sch->gs;

    int snapshot_counter = 0;

    while (sch->running) {
        if (gs->status != GAME_RUNNING) break;

        // ---- 1 second tick interval (Section 3) ---------------------------
        sleep_one_second();
        if (!sch->running || gs->status != GAME_RUNNING) break;

        // ---- Clear expired stuns ------------------------------------------
        clear_expired_stuns(gs);

        // ---- Tick stamina -------------------------------------------------
        tick_stamina(gs);

        // ---- Periodic arrival snapshot (every 5 seconds) ------------------
        if (++snapshot_counter >= 5) {
            snapshot_counter = 0;
            log_arrival_snapshot(gs);
        }

        // ---- Pick a winner ------------------------------------------------
        bool asp_paused = sch->asp_paused;
        int winner = pick_winner(gs, asp_paused);
        if (winner < 0) continue;     // no one ready yet

        // ---- Dispatch the turn --------------------------------------------
        DispatchResult dr = dispatch_turn(gs, winner);

        // ---- Ultimate Ability: signal the arbiter to stop ASP ------------
        // The actual SIGSTOP/SIGCONT handling lives in arbiter.cpp because
        // it knows the asp_pid. The scheduler just sets the asp_paused flag
        // and lets the arbiter's signal logic do the rest.
        //
        // The arbiter installs a SIGUSR2 handler on itself that triggers the
        // SIGSTOP+alarm sequence. Here we send ourselves SIGUSR2 to wake
        // that handler. We use pthread_kill on the arbiter's main pthread
        // (set up in arbiter.cpp).
        //
        // But wait — we ALREADY are inside the arbiter process! So we just
        // raise(SIGUSR2) on ourselves. The arbiter's main thread has the
        // handler installed via sigaction.
        if (dr.ultimate_triggered) {
            log_action(gs, "[ULTIMATE] entity %d triggers - pausing ASP for %ds",
                       dr.ultimate_attacker_id, ULTIMATE_PAUSE_SEC);
            sch->asp_paused        = true;
            sch->asp_pause_started = now_seconds();
            // Tell the arbiter's main thread to do the SIGSTOP + alarm.
            raise(SIGUSR2);
        }

        // ---- Game end? ----------------------------------------------------
        if (dr.game_ended) {
            log_action(gs, "[SCHEDULER] game ended, exiting loop");
            break;
        }
    }

    return NULL;
}

// =============================================================================
// Public API
// =============================================================================

int scheduler_start(Scheduler* sch, GameState* gs)
{
    if (!sch || !gs) return -1;
    memset(sch, 0, sizeof(*sch));
    sch->gs               = gs;
    sch->running          = true;
    sch->asp_paused       = false;
    sch->asp_pause_started = 0;
    int rc = pthread_create(&sch->thread, NULL, scheduler_main, sch);
    if (rc != 0) {
        sch->running = false;
        return rc;
    }
    return 0;
}

void scheduler_stop(Scheduler* sch)
{
    if (!sch) return;
    if (!sch->running) return;
    sch->running = false;
    pthread_join(sch->thread, NULL);
}

void scheduler_mark_asp_paused(Scheduler* sch)
{
    if (!sch) return;
    sch->asp_paused        = true;
    sch->asp_pause_started = now_seconds();
}

void scheduler_mark_asp_resumed(Scheduler* sch)
{
    if (!sch) return;
    sch->asp_paused = false;
}
