// =============================================================================
// scheduler.h — Temporal scheduler (Section 3, with Section 5/8 hooks)
// =============================================================================
// The scheduler is THE main loop of the Arbiter. It runs in its own pthread
// and implements the project's central "temporal scheduling model":
//
//   * Each second, every alive entity's stamina increases by its speed.
//   * When one or more entities reach max_stamina, the scheduler picks the
//     winning entity (lowest entity id wins ties — deterministic).
//   * Stunned entities are skipped until their 3-second stun expires
//     (Section 5).
//   * If ASP is paused due to Ultimate (Section 8), no NPC can be picked
//     during the pause window — only players.
//   * Once an entity is picked, the scheduler signals its turn_ready
//     semaphore and waits on action_submitted with NPC_TURN_TIMEOUT_SEC
//     (Section 8) for NPCs and indefinitely for players.
//   * On NPC timeout, the scheduler injects "Skip" and applies it.
//
// The scheduler does NOT call apply_action in this thread directly —
// apply_action handles its own locking, and we never want lock contention
// to delay the tick cadence. The architecture is:
//
//   tick (1 Hz) -> pick winner -> dispatch turn (sem post + wait) -> apply
//
// All of these happen on the same scheduler thread, sequentially. The
// scheduler's "tick cadence" is about cumulative stamina accumulation,
// not about parallelism.
//
// Dependencies: shared.h, actions.h.
// =============================================================================

#ifndef CHRONO_RIFT_SCHEDULER_H
#define CHRONO_RIFT_SCHEDULER_H

#include "shared.h"

// Control block owned by the Arbiter. Lives in arbiter-local memory.
struct Scheduler {
    pthread_t thread;
    volatile bool running;       // arbiter-local stop flag
    GameState* gs;

    // Ultimate Ability pause state (Section 8).
    // Set to true when Ultimate fires; cleared by the SIGALRM handler.
    // The handler is installed in arbiter.cpp; see ultimate_pause_active().
    volatile bool asp_paused;
    time_t        asp_pause_started;   // wall-clock when SIGSTOP was sent
};

// Spawn the scheduler thread. Returns 0 on success.
int  scheduler_start(Scheduler* sch, GameState* gs);

// Ask the scheduler to exit and join the thread.
void scheduler_stop(Scheduler* sch);

// Called by the Arbiter when Ultimate Ability fires. Marks ASP as paused
// and starts the 10-second window. The actual SIGSTOP delivery happens in
// arbiter.cpp where the asp_pid is tracked. This function only flips the
// scheduler's flag.
void scheduler_mark_asp_paused(Scheduler* sch);

// Called by the SIGALRM handler in arbiter.cpp when the pause expires.
// Clears the asp_paused flag. After this returns, the Arbiter sends
// SIGCONT to the ASP process.
void scheduler_mark_asp_resumed(Scheduler* sch);

#endif // CHRONO_RIFT_SCHEDULER_H
