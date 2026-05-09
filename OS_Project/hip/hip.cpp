// =============================================================================
// hip.cpp — Human Interfacing Process (SFML edition)
// =============================================================================
// Section 2 of the project statement:
//   * Multithreaded — one pthread per player character.
//   * Only the active player's thread processes input. Other player
//     threads remain idle (blocked on their turn_ready semaphore).
//   * HIP must NOT directly modify the global game state. It writes
//     pending_action / pending_target_id / pending_weapon_idx /
//     pending_artifact, then posts action_submitted.
//
// Section 5 (stun): SIGUSR1 handler that nanosleeps for STUN_DURATION_SEC.
// Section 9 (UI): SFML window with a dedicated rendering thread.
// Section 10 (quit): pressing Q or ESC sends SIGTERM to the Arbiter.
//
// Threading model:
//   Main thread    — owns the SFML window. Runs the event loop and the
//                    rendering at 60 FPS. Pushes input events onto a
//                    HIP-internal thread-safe queue. (The window's owning
//                    thread is the only one allowed to poll its events
//                    or draw on it — SFML 2.x rule.)
//
//   Player threads — one per player character. Block on turn_ready.
//                    When woken, drain stale events, then pop new events
//                    and translate them into pending_action. Post
//                    action_submitted.
//
// Event queue is HIP-internal (lives in HIP's address space, not in
// shared memory). Bounded ring buffer + mutex + counting semaphore.
//
// Build: linked against -lsfml-graphics -lsfml-window -lsfml-system + -lrt.
// =============================================================================

#include "shared.h"
#include "ui_renderer.h"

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
// Process-global state (HIP-local; not in shared memory)
// -----------------------------------------------------------------------------

static GameState* g_gs        = NULL;
static EventQueue g_evtq;
static UIContext* g_ui_ctx    = NULL;

static pthread_t  g_player_threads[MAX_ENTITIES];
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

// =============================================================================
// Signal handlers
// =============================================================================

// SIGUSR1 — stun. The receiving thread blocks for STUN_DURATION_SEC seconds.
// Async-signal-safe (nanosleep is on the POSIX async-safe list).
static void sigusr1_handler(int /*sig*/)
{
    struct timespec ts;
    ts.tv_sec  = STUN_DURATION_SEC;
    ts.tv_nsec = 0;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { /* resume */ }
}

// SIGTERM — graceful shutdown. Wake all player threads and request the
// UI to close. Async-signal-safe.
static void sigterm_handler(int /*sig*/)
{
    g_running = false;
    if (g_gs) {
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            sem_post(&g_gs->entities[i].turn_ready);
        }
    }
    // Push a sentinel event so any thread waiting on the queue wakes up.
    UIEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = UI_EVT_WINDOW_CLOSED;
    evtq_push(&g_evtq, ev);

    // Tell the main thread to exit the SFML loop. ui_request_close just
    // flips a volatile flag — async-safe.
    if (g_ui_ctx) ui_request_close(g_ui_ctx);
}

static void install_signal_handlers()
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigterm_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);
}

// =============================================================================
// Helpers for translating menu keystrokes into pending_action fields
// =============================================================================

struct PendingFields {
    ActionType action;
    int        target_id;
    int        weapon_idx;
    int        artifact_idx;
};

static PendingFields make_skip()
{
    return PendingFields{ ACT_SKIP, -1, -1, -1 };
}

// Map a digit/letter to an entity id and verify it's a live enemy.
static int resolve_enemy_target_by_key(GameState* gs, int key)
{
    int id = -1;
    if (key >= '0' && key <= '9')      id = key - '0';
    else if (key >= 'a' && key <= 'z') id = 10 + (key - 'a');
    else if (key >= 'A' && key <= 'Z') id = 10 + (key - 'A');
    if (id < 0 || id >= MAX_ENTITIES) return -1;

    bool ok = false;
    if (robust_lock(&gs->state_mutex) == 0) {
        ok = (gs->entities[id].kind == KIND_ENEMY) && gs->entities[id].alive;
        pthread_mutex_unlock(&gs->state_mutex);
    }
    return ok ? id : -1;
}

// Resolve from a click — accept only live enemies.
static int resolve_enemy_target_by_click(GameState* gs, int clicked_entity)
{
    if (clicked_entity < 0 || clicked_entity >= MAX_ENTITIES) return -1;
    bool ok = false;
    if (robust_lock(&gs->state_mutex) == 0) {
        ok = (gs->entities[clicked_entity].kind == KIND_ENEMY)
             && gs->entities[clicked_entity].alive;
        pthread_mutex_unlock(&gs->state_mutex);
    }
    return ok ? clicked_entity : -1;
}

static int resolve_weapon_slot(GameState* gs, int player_id, int key)
{
    int slot = -1;
    if (key >= '0' && key <= '9')      slot = key - '0';
    else if (key >= 'a' && key <= 'j') slot = 10 + (key - 'a');
    if (slot < 0 || slot >= INVENTORY_SLOTS) return -1;
    bool occupied = false;
    if (robust_lock(&gs->state_mutex) == 0) {
        occupied = (gs->entities[player_id].inventory_type[slot] != WEAPON_NONE);
        pthread_mutex_unlock(&gs->state_mutex);
    }
    return occupied ? slot : -1;
}

static int resolve_lts_index(GameState* gs, int player_id, int key)
{
    int idx = -1;
    if (key >= '0' && key <= '9')      idx = key - '0';
    else if (key >= 'a' && key <= 'j') idx = 10 + (key - 'a');
    if (idx < 0) return -1;
    int count = 0;
    if (robust_lock(&gs->state_mutex) == 0) {
        count = gs->entities[player_id].long_term_count;
        pthread_mutex_unlock(&gs->state_mutex);
    }
    return (idx < count) ? idx : -1;
}

static int resolve_artifact(int key)
{
    if (key == 's' || key == 'S') return ART_SOLAR_CORE;
    if (key == 'l' || key == 'L') return ART_LUNAR_BLADE;
    if (key == 'e' || key == 'E') return ART_ECLIPSE_RELIC;
    return -1;
}

// Wait for an event — either a key press or a mouse click. Returns the
// raw UIEvent. Loops until a usable event arrives or shutdown is requested.
//
// Inactive player threads NEVER call this (they're blocked on turn_ready).
// Only the active player's thread reads the event queue, satisfying
// Section 2's "only the active player processes input" rule.
static bool wait_for_event(UIEvent* out)
{
    while (g_running && g_gs->status == GAME_RUNNING) {
        if (evtq_pop_timeout(&g_evtq, out, 250)) {
            if (out->type == UI_EVT_WINDOW_CLOSED) return false;
            return true;
        }
    }
    return false;
}

// Wait specifically for a key OR a target-click on an enemy. Used in the
// "now pick a target" sub-state.
static int wait_for_target(GameState* gs)
{
    UIEvent ev;
    while (wait_for_event(&ev)) {
        if (ev.type == UI_EVT_KEY) {
            int t = resolve_enemy_target_by_key(gs, ev.key_code);
            if (t >= 0) return t;
            log_action(gs, "[HIP] invalid target key '%c', try again", ev.key_code);
        } else if (ev.type == UI_EVT_MOUSE_CLICK) {
            int t = resolve_enemy_target_by_click(gs, ev.clicked_entity);
            if (t >= 0) return t;
            log_action(gs, "[HIP] click did not hit a live enemy");
        }
    }
    return -1;
}

// =============================================================================
// Per-player thread
// =============================================================================

static void* player_thread_main(void* arg)
{
    int player_id = (int)(intptr_t)arg;
    GameState* gs = g_gs;
    if (!gs) return NULL;

    if (robust_lock(&gs->state_mutex) == 0) {
        gs->entities[player_id].pid = getpid();
        pthread_mutex_unlock(&gs->state_mutex);
    }

    while (g_running) {
        int rc;
        do { rc = sem_wait(&gs->entities[player_id].turn_ready); }
        while (rc == -1 && errno == EINTR);

        if (!g_running)             break;
        if (gs->status != GAME_RUNNING) break;

        bool is_us = false, alive = false;
        if (robust_lock(&gs->state_mutex) == 0) {
            is_us = (gs->active_entity_id == player_id);
            alive = gs->entities[player_id].alive;
            pthread_mutex_unlock(&gs->state_mutex);
        }
        if (!is_us) continue;

        if (!alive) {
            // Force-Skip so the scheduler continues.
            PendingFields pf = make_skip();
            if (robust_lock(&gs->state_mutex) == 0) {
                gs->entities[player_id].pending_action     = pf.action;
                gs->entities[player_id].pending_target_id  = pf.target_id;
                gs->entities[player_id].pending_weapon_idx = pf.weapon_idx;
                gs->entities[player_id].pending_artifact   = pf.artifact_idx;
                pthread_mutex_unlock(&gs->state_mutex);
            }
            sem_post(&gs->entities[player_id].action_submitted);
            continue;
        }

        // Drain stale events from any previous turn — only fresh keystrokes
        // from this turn count.
        evtq_drain(&g_evtq);

        PendingFields pf = make_skip();
        UIEvent ev;
        if (!wait_for_event(&ev)) goto submit;

        // Mouse clicks at the menu stage select Strike on the clicked enemy.
        if (ev.type == UI_EVT_MOUSE_CLICK) {
            int t = resolve_enemy_target_by_click(gs, ev.clicked_entity);
            if (t >= 0) {
                pf.action    = ACT_ATTACK_STRIKE;
                pf.target_id = t;
                goto submit;
            }
            log_action(gs, "[HIP] click missed; choose a menu key (1-9)");
            // fall through and wait for a key
            if (!wait_for_event(&ev)) goto submit;
        }

        if (ev.type != UI_EVT_KEY) goto submit;

        switch (ev.key_code) {
        case UI_KEY_1: {
            int t = wait_for_target(gs);
            if (t < 0) break;
            pf.action = ACT_ATTACK_STRIKE; pf.target_id = t; break;
        }
        case UI_KEY_2: {
            int t = wait_for_target(gs);
            if (t < 0) break;
            pf.action = ACT_ATTACK_EXHAUST; pf.target_id = t; break;
        }
        case UI_KEY_3: {
            // Use Weapon: read weapon slot, then target.
            UIEvent w_ev;
            if (!wait_for_event(&w_ev) || w_ev.type != UI_EVT_KEY) break;
            int slot = resolve_weapon_slot(gs, player_id, w_ev.key_code);
            if (slot < 0) {
                log_action(gs, "[HIP] empty weapon slot '%c'", w_ev.key_code);
                break;
            }
            int t = wait_for_target(gs);
            if (t < 0) break;
            pf.action = ACT_USE_WEAPON; pf.target_id = t; pf.weapon_idx = slot;
            break;
        }
        case UI_KEY_4: {
            UIEvent w_ev;
            if (!wait_for_event(&w_ev) || w_ev.type != UI_EVT_KEY) break;
            int idx = resolve_lts_index(gs, player_id, w_ev.key_code);
            if (idx < 0) {
                log_action(gs, "[HIP] invalid LTS index '%c'", w_ev.key_code);
                break;
            }
            pf.action = ACT_SWAP_IN; pf.weapon_idx = idx;
            break;
        }
        case UI_KEY_5: pf.action = ACT_HEAL;          break;
        case UI_KEY_6: pf.action = ACT_SKIP;          break;
        case UI_KEY_7: pf.action = ACT_ULTIMATE;      break;
        case UI_KEY_8: pf.action = ACT_PICKUP_WEAPON; break;
        case UI_KEY_9: {
            UIEvent a_ev;
            if (!wait_for_event(&a_ev) || a_ev.type != UI_EVT_KEY) break;
            int aid = resolve_artifact(a_ev.key_code);
            if (aid < 0) { log_action(gs, "[HIP] invalid artifact '%c'", a_ev.key_code); break; }
            pf.action = ACT_LOCK_ARTIFACT; pf.artifact_idx = aid;
            break;
        }
        case UI_KEY_0: {
            UIEvent a_ev;
            if (!wait_for_event(&a_ev) || a_ev.type != UI_EVT_KEY) break;
            int aid = resolve_artifact(a_ev.key_code);
            if (aid < 0) { log_action(gs, "[HIP] invalid artifact '%c'", a_ev.key_code); break; }
            pf.action = ACT_RELEASE_ARTIFACT; pf.artifact_idx = aid;
            break;
        }
        case UI_KEY_Q:
        case UI_KEY_ESC: {
            log_action(gs, "[HIP] player %d quits — sending SIGTERM to arbiter",
                       player_id);
            pid_t apid = 0;
            if (robust_lock(&gs->state_mutex) == 0) {
                apid = gs->arbiter_pid;
                pthread_mutex_unlock(&gs->state_mutex);
            }
            if (apid > 0) kill(apid, SIGTERM);
            pf = make_skip();
            break;
        }
        default:
            log_action(gs, "[HIP] unknown key '%c' (%d) — Skip",
                       ev.key_code > 0 ? ev.key_code : '?', ev.key_code);
            pf = make_skip();
            break;
        }

    submit:
        if (robust_lock(&gs->state_mutex) == 0) {
            Entity& e = gs->entities[player_id];
            e.pending_action     = pf.action;
            e.pending_target_id  = pf.target_id;
            e.pending_weapon_idx = pf.weapon_idx;
            e.pending_artifact   = pf.artifact_idx;
            pthread_mutex_unlock(&gs->state_mutex);
        }
        sem_post(&gs->entities[player_id].action_submitted);
    }

    return NULL;
}

// =============================================================================
// Spawn/join player threads
// =============================================================================

static int spawn_player_threads()
{
    int spawned = 0;
    for (int i = 0; i < MAX_ENTITIES; ++i) g_thread_started[i] = false;

    int kinds[MAX_ENTITIES];
    bool alive[MAX_ENTITIES];
    if (robust_lock(&g_gs->state_mutex) != 0) return -1;
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        kinds[i] = g_gs->entities[i].kind;
        alive[i] = g_gs->entities[i].alive;
    }
    pthread_mutex_unlock(&g_gs->state_mutex);

    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (kinds[i] != KIND_PLAYER) continue;
        if (!alive[i])               continue;
        int rc = pthread_create(&g_player_threads[i], NULL,
                                player_thread_main, (void*)(intptr_t)i);
        if (rc == 0) {
            g_thread_started[i] = true;
            spawned++;
        } else {
            fprintf(stderr, "[hip] pthread_create failed for player %d: %s\n",
                    i, strerror(rc));
        }
    }
    return spawned;
}

static void join_player_threads()
{
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (g_thread_started[i]) {
            sem_post(&g_gs->entities[i].turn_ready);
        }
    }
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (g_thread_started[i]) {
            pthread_join(g_player_threads[i], NULL);
            g_thread_started[i] = false;
        }
    }
}

// =============================================================================
// main
// =============================================================================

int main()
{
    g_gs = shm_attach();
    if (!g_gs) {
        fprintf(stderr, "[hip] could not attach to shared memory; is the arbiter running?\n");
        return 1;
    }

    install_signal_handlers();
    evtq_init(&g_evtq);

    if (robust_lock(&g_gs->state_mutex) == 0) {
        g_gs->hip_pid = getpid();
        pthread_mutex_unlock(&g_gs->state_mutex);
    }
    log_action(g_gs, "[HIP] attached, pid=%d", (int)getpid());

    // Wait for arbiter to set num_players.
    for (int i = 0; i < 100; ++i) {
        bool ready = false;
        if (robust_lock(&g_gs->state_mutex) == 0) {
            ready = (g_gs->num_players > 0);
            pthread_mutex_unlock(&g_gs->state_mutex);
        }
        if (ready) break;
        if (g_gs->status != GAME_RUNNING) break;
        usleep(100 * 1000);
    }

    if (g_gs->status != GAME_RUNNING) {
        log_action(g_gs, "[HIP] game already ended at startup, exiting");
        evtq_destroy(&g_evtq);
        shm_detach(g_gs);
        return 0;
    }

    // Initialize SFML window and font.
    g_ui_ctx = ui_init(g_gs, &g_evtq);
    if (!g_ui_ctx) {
        fprintf(stderr, "[hip] ui_init failed (display unavailable?). "
                        "If running under Docker, ensure DISPLAY is set "
                        "(e.g., -e DISPLAY=$DISPLAY -v /tmp/.X11-unix:/tmp/.X11-unix).\n");
        evtq_destroy(&g_evtq);
        shm_detach(g_gs);
        return 1;
    }

    int n = spawn_player_threads();
    log_action(g_gs, "[HIP] spawned %d player thread(s)", n);

    if (n == 0) {
        log_action(g_gs, "[HIP] no players to manage, exiting");
        ui_shutdown(g_ui_ctx);
        evtq_destroy(&g_evtq);
        shm_detach(g_gs);
        return 0;
    }

    // Run the SFML main loop on this thread (it OWNS the window).
    // Returns when the window is closed or the game ends.
    ui_run_main_loop(g_ui_ctx);

    // ---- Shutdown ---------------------------------------------------------
    log_action(g_gs, "[HIP] UI loop exited, beginning shutdown");
    g_running = false;

    // Wake any player threads that might be blocked on the event queue.
    UIEvent shutdown_ev;
    memset(&shutdown_ev, 0, sizeof(shutdown_ev));
    shutdown_ev.type = UI_EVT_WINDOW_CLOSED;
    for (int i = 0; i < MAX_ENTITIES; ++i) evtq_push(&g_evtq, shutdown_ev);

    // Tell the arbiter the user wants to quit (only if the game is still
    // running — if the arbiter ended the game itself we don't double-signal).
    if (g_gs->status == GAME_RUNNING) {
        pid_t apid = 0;
        if (robust_lock(&g_gs->state_mutex) == 0) {
            apid = g_gs->arbiter_pid;
            pthread_mutex_unlock(&g_gs->state_mutex);
        }
        if (apid > 0) kill(apid, SIGTERM);
    }

    join_player_threads();
    log_action(g_gs, "[HIP] all player threads joined, exiting cleanly");

    ui_shutdown(g_ui_ctx);
    g_ui_ctx = NULL;
    evtq_destroy(&g_evtq);
    shm_detach(g_gs);
    return 0;
}
