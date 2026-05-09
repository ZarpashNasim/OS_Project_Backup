// =============================================================================
// arbiter.cpp — Central authority process (main entry point)
// =============================================================================
// The Arbiter is THE central process. It:
//
//   1. Creates the shared memory segment (the "world").
//   2. Prompts the user for party size (1-4 players).
//   3. Determines random enemy count (2-9) from the roll seed.
//   4. Initializes every entity's stats (Section 10 formulas).
//   5. Installs signal handlers (SIGUSR2/SIGALRM/SIGTERM/SIGINT/SIGCHLD).
//   6. Spawns the renderer, deadlock detector, and scheduler threads.
//   7. Waits for HIP and ASP to attach.
//   8. Idles while the game runs.
//   9. On game end (win/lose/quit), shuts everything down cleanly.
//
// Signal handler architecture:
//   * SIGUSR2  — raised by the scheduler when Ultimate Ability fires.
//                Handler: kill(asp_pid, SIGSTOP); alarm(10).
//   * SIGALRM  — fires 10 seconds after Ultimate. Handler:
//                kill(asp_pid, SIGCONT); scheduler.asp_paused = false;
//   * SIGTERM  — quit condition (Section 10): sent by HIP when player quits.
//                Handler: gs->status = GAME_QUIT; main loop notices.
//   * SIGINT   — Ctrl+C. Same as SIGTERM.
//
// Roll number sourcing:
//   * argv[1] if given — preferred (e.g. ./arbiter 24001234)
//   * env var ROLL_NO — fallback for Docker convenience
//   * hardcoded default 24000000 if neither — game runs but with a warning.
// =============================================================================

#include "shared.h"
#include "inventory.h"
#include "artifacts.h"
#include "actions.h"
#include "scheduler.h"

#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>

// -----------------------------------------------------------------------------
// File-scope state used by signal handlers
// -----------------------------------------------------------------------------
//
// Signal handlers run on whichever thread the kernel chose. They cannot
// take pointers from local variables, so anything they need must be stored
// at file scope. All fields are volatile sig_atomic_t or pointers (which
// are atomic on x86 for word-sized writes).

static GameState*        g_gs        = NULL;
static Scheduler*        g_scheduler = NULL;
static DeadlockDetector* g_deadlock  = NULL;
static volatile sig_atomic_t g_quit_requested = 0;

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
// Signal handlers (all async-signal-safe)
// =============================================================================
// Rules: only async-safe functions (kill, alarm, _exit, write). NO printf,
// NO mutexes, NO log_action.

// SIGUSR2 — Ultimate triggered. Stop ASP and arm a 10-second alarm.
static void sigusr2_handler(int /*sig*/)
{
    if (!g_gs) return;
    pid_t asp_pid = g_gs->asp_pid;
    if (asp_pid > 0) {
        kill(asp_pid, SIGSTOP);
    }
    // Schedule SIGALRM in 10 seconds. alarm() is async-safe.
    alarm(ULTIMATE_PAUSE_SEC);
}

// SIGALRM — Ultimate pause expired. Resume ASP and clear scheduler flag.
static void sigalrm_handler(int /*sig*/)
{
    if (g_gs) {
        pid_t asp_pid = g_gs->asp_pid;
        if (asp_pid > 0) {
            kill(asp_pid, SIGCONT);
        }
    }
    if (g_scheduler) {
        // scheduler_mark_asp_resumed flips a volatile bool — safe in a
        // handler. No mutex, no allocation.
        g_scheduler->asp_paused = false;
    }
}

// SIGTERM / SIGINT — quit condition. Mark the world as QUITTING and let
// the main thread shut everything down. Just flip flags here.
static void sigterm_handler(int /*sig*/)
{
    g_quit_requested = 1;
}

// SIGCHLD — defensive: log if HIP or ASP die unexpectedly.
// We just record the fact — main loop reads g_quit_requested and the
// status fields and decides what to do. The reaping happens in main.
static void sigchld_handler(int /*sig*/)
{
    // Best-effort non-blocking wait. We're not the parent, so this usually
    // returns -1 / ECHILD. The handler exists primarily to prevent default
    // SIGCHLD behavior from interfering with sem_timedwait (which can return
    // -1/EINTR if a signal isn't restartable).
    int saved_errno = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0) { /* drain */ }
    errno = saved_errno;
}

static void install_signal_handlers()
{
    struct sigaction sa;

    // SIGUSR2 - Ultimate fired
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigusr2_handler;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGALRM);   // block SIGALRM during this handler
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR2, &sa, NULL);

    // SIGALRM - Ultimate pause expired
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigalrm_handler;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR2);   // block SIGUSR2 during this handler
    sa.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);

    // SIGTERM - quit
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigterm_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    // SIGCHLD - reap dead children (defensive)
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    // SIGPIPE - ignore (we don't use pipes, but be defensive about stdout/stderr).
    signal(SIGPIPE, SIG_IGN);
}

// =============================================================================
// Initial setup helpers
// =============================================================================

// Parse the roll number. Returns 0 if no value is supplied (caller will
// substitute a default and warn).
static uint64_t parse_roll(int argc, char** argv)
{
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        return strtoull(argv[1], NULL, 10);
    }
    const char* env = getenv("ROLL_NO");
    if (env && *env) {
        return strtoull(env, NULL, 10);
    }
    return 0;
}

// Prompt the user for party size. Reads a single digit from stdin. If
// stdin is closed or empty, defaults to 1 (so the game still runs in
// non-interactive Docker test environments).
static int prompt_party_size()
{
    fprintf(stdout,
        "\n"
        "===== CHRONO RIFT =====\n"
        "How many player characters? [1-%d, default 1]: ", MAX_PLAYERS);
    fflush(stdout);

    char line[32];
    if (!fgets(line, sizeof(line), stdin)) {
        fprintf(stdout, "(no input — defaulting to 1)\n");
        return 1;
    }
    int n = 0;
    for (char* p = line; *p; ++p) {
        if (isdigit((unsigned char)*p)) { n = n * 10 + (*p - '0'); }
        else break;
    }
    if (n < 1) n = 1;
    if (n > MAX_PLAYERS) n = MAX_PLAYERS;
    return n;
}

// Initialize all entities: place players in slots 0..num_players-1,
// enemies in slots MAX_PLAYERS..MAX_PLAYERS+num_enemies-1.
static void init_all_entities(GameState* gs, uint64_t roll,
                              int num_players, int num_enemies)
{
    if (robust_lock(&gs->state_mutex) != 0) return;

    gs->roll_seed   = roll;
    gs->num_players = num_players;
    gs->num_enemies = num_enemies;

    for (int i = 0; i < num_players; ++i) {
        Entity& e = gs->entities[i];
        e.id = i;
        init_player_stats(e, roll, num_players);
        e.kind = KIND_PLAYER;
        e.alive = true;
    }
    for (int j = 0; j < num_enemies; ++j) {
        int slot = MAX_PLAYERS + j;
        Entity& e = gs->entities[slot];
        e.id = slot;
        init_enemy_stats(e, roll);
        e.kind = KIND_ENEMY;
        e.alive = true;
    }

    pthread_mutex_unlock(&gs->state_mutex);
}

// Wait up to `timeout_sec` seconds for both HIP and ASP to register their
// pids. Returns true if both attached.
static bool wait_for_subprocesses(GameState* gs, int timeout_sec)
{
    int waited_ms = 0;
    int max_ms = timeout_sec * 1000;
    while (waited_ms < max_ms) {
        bool hip_ok = (gs->hip_pid > 0);
        bool asp_ok = (gs->asp_pid > 0);
        if (hip_ok && asp_ok) return true;
        usleep(100 * 1000);
        waited_ms += 100;
    }
    return false;
}

// Wait for the game to end OR for a quit signal. Polls every 200ms.
static void wait_for_game_end(GameState* gs)
{
    while (true) {
        if (g_quit_requested) {
            // SIGTERM received — flip status to QUIT.
            if (robust_lock(&gs->state_mutex) == 0) {
                if (gs->status == GAME_RUNNING) gs->status = GAME_QUIT;
                pthread_mutex_unlock(&gs->state_mutex);
            }
            return;
        }
        if (gs->status != GAME_RUNNING) return;
        usleep(200 * 1000);
    }
}

// Tell HIP and ASP to shut down by sending SIGTERM. They handle it
// gracefully (see hip.cpp and asp.cpp). Then wait briefly for them to exit.
static void shutdown_subprocesses(GameState* gs)
{
    pid_t hip = 0, asp = 0;
    if (robust_lock(&gs->state_mutex) == 0) {
        hip = gs->hip_pid;
        asp = gs->asp_pid;
        pthread_mutex_unlock(&gs->state_mutex);
    }
    if (hip > 0) kill(hip, SIGTERM);
    if (asp > 0) kill(asp, SIGTERM);

    // Give them up to 3 seconds to exit. Since they're not our children
    // we can't waitpid; we just sleep.
    sleep(2);

    // If they're still alive, escalate to SIGKILL.
    if (hip > 0 && kill(hip, 0) == 0) kill(hip, SIGKILL);
    if (asp > 0 && kill(asp, 0) == 0) kill(asp, SIGKILL);
}

// =============================================================================
// main
// =============================================================================

int main(int argc, char** argv)
{
    // ---- Parse roll number -------------------------------------------------
    uint64_t roll = parse_roll(argc, argv);
    if (roll == 0) {
        fprintf(stderr,
            "[arbiter] WARNING: no roll number provided. Pass it as argv[1] "
            "or set ROLL_NO. Using default 24000000.\n");
        roll = 24000000UL;
    }
    fprintf(stdout, "[arbiter] using roll seed %llu\n",
            (unsigned long long)roll);

    // Seed the C RNG. Used for enemy count, enemy stats, weapon drops, AI.
    // Per the spec, the roll number drives all randomness.
    srand((unsigned)roll);

    // ---- Prompt for party size --------------------------------------------
    int num_players = prompt_party_size();
    fprintf(stdout, "[arbiter] party size: %d\n", num_players);

    // Random enemy count [2, 9] (Section 10).
    int num_enemies = 2 + (rand() % 8);   // 2..9 inclusive
    if (num_enemies < 2) num_enemies = 2;
    if (num_enemies > MAX_ENEMIES) num_enemies = MAX_ENEMIES;
    fprintf(stdout, "[arbiter] enemies this run: %d\n", num_enemies);

    // ---- Create shared memory ---------------------------------------------
    g_gs = shm_create();
    if (!g_gs) {
        fprintf(stderr, "[arbiter] shm_create failed\n");
        return 1;
    }
    g_gs->arbiter_pid = getpid();

    log_action(g_gs, "[ARBITER] started, pid=%d, roll=%llu",
               (int)getpid(), (unsigned long long)roll);

    // Initialize all entities BEFORE anyone attaches — HIP and ASP poll on
    // num_players / num_enemies > 0 to know we're ready.
    init_all_entities(g_gs, roll, num_players, num_enemies);
    log_action(g_gs, "[ARBITER] initialized %d players, %d enemies",
               num_players, num_enemies);

    // ---- Install signal handlers (now safe — gs exists) -------------------
    install_signal_handlers();

    // ---- Wait for HIP and ASP ---------------------------------------------
    fprintf(stdout, "[arbiter] waiting for HIP and ASP to attach...\n");
    if (!wait_for_subprocesses(g_gs, 30)) {
        fprintf(stderr,
            "[arbiter] HIP and/or ASP did not attach in 30s. "
            "Did you launch them with './hip & ./asp &' ?\n");
        // Still try to run if at least one attached — the user might want to
        // see the game state. But practically, exit cleanly.
        shm_destroy(g_gs);
        return 1;
    }
    fprintf(stdout, "[arbiter] HIP pid=%d, ASP pid=%d — all systems go.\n",
            (int)g_gs->hip_pid, (int)g_gs->asp_pid);
    log_action(g_gs, "[ARBITER] HIP=%d ASP=%d attached",
               (int)g_gs->hip_pid, (int)g_gs->asp_pid);

    // Brief pause so the user can see the startup messages before the
    // renderer takes over the screen.
    sleep(1);

    // ---- Start subsystem threads ------------------------------------------
    // The renderer lives in HIP now (it owns the SFML window). The arbiter
    // only runs the scheduler and deadlock detector — no UI of its own.
    DeadlockDetector deadlock;
    if (deadlock_detector_start(&deadlock, g_gs) != 0) {
        fprintf(stderr, "[arbiter] deadlock_detector_start failed\n");
        shm_destroy(g_gs);
        return 1;
    }
    g_deadlock = &deadlock;

    Scheduler scheduler;
    if (scheduler_start(&scheduler, g_gs) != 0) {
        fprintf(stderr, "[arbiter] scheduler_start failed\n");
        deadlock_detector_stop(&deadlock);
        shm_destroy(g_gs);
        return 1;
    }
    g_scheduler = &scheduler;

    log_action(g_gs, "[ARBITER] all subsystems online - game running");

    // ---- Main loop: wait for game end -------------------------------------
    wait_for_game_end(g_gs);

    log_action(g_gs, "[ARBITER] game ended (status=%d), shutting down",
               (int)g_gs->status);

    // ---- Shutdown sequence (order matters!) -------------------------------
    // 1. Stop the scheduler first so no more turns get dispatched.
    scheduler_stop(&scheduler);
    g_scheduler = NULL;

    // 2. Stop the deadlock detector.
    deadlock_detector_stop(&deadlock);
    g_deadlock = NULL;

    // 3. Tell HIP and ASP to exit. HIP closes its SFML window in response.
    shutdown_subprocesses(g_gs);

    // 4. Final log line and SHM teardown.
    log_action(g_gs, "[ARBITER] all subsystems halted");

    // Brief pause before destroying SHM so any final log writes flush.
    usleep(200 * 1000);

    fprintf(stdout, "\n[arbiter] game over. status=%d, kills=%d\n",
            (int)g_gs->status, g_gs->enemies_killed);

    shm_destroy(g_gs);
    g_gs = NULL;
    return 0;
}
