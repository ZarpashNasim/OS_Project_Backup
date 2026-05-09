// =============================================================================
// shared.cpp — Implementations of shared memory helpers and global constants
// =============================================================================
// Depends only on shared.h. No game logic lives here — this file provides:
//   * The static WEAPON_TABLE (Section 10 weapon stats)
//   * shm_create() / shm_attach() / shm_detach() / shm_destroy()
//     — POSIX shared memory wrappers using shm_open + mmap
//   * log_action()  — thread-safe ring buffer append for the on-screen log
//   * Name lookups for actions, weapons, artifacts (used by UI and logging)
//
// Only POSIX primitives are used (shm_open, mmap, sem_init, pthread_mutex_*).
// No std::thread / std::mutex / std::atomic — those are explicitly forbidden.
// =============================================================================

#include "shared.h"

#include <fcntl.h>      // O_CREAT, O_RDWR, O_EXCL
#include <sys/mman.h>   // shm_open, mmap, munmap, shm_unlink
#include <sys/stat.h>   // mode constants (S_IRUSR, S_IWUSR)
#include <unistd.h>     // ftruncate, close, usleep, getpid
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>

// =============================================================================
// Static weapon table (Section 10 Weapon Inventory and Damage Table)
// =============================================================================
// Order matches enum WeaponId in shared.h. Slot sizes and damages are taken
// directly from the project statement.

const WeaponDef WEAPON_TABLE[MAX_WEAPON_TYPES] = {
    { "Solar Core",     10, 95 },   // WEAPON_SOLAR_CORE       = 0
    { "Lunar Blade",    10, 90 },   // WEAPON_LUNAR_BLADE      = 1
    { "Iron Halberd",    7, 55 },   // WEAPON_IRON_HALBERD     = 2
    { "Venom Dagger",    4, 30 },   // WEAPON_VENOM_DAGGER     = 3
    { "Thunderstaff",    6, 50 },   // WEAPON_THUNDERSTAFF     = 4
    { "Obsidian Axe",    5, 45 },   // WEAPON_OBSIDIAN_AXE     = 5
    { "Frostbow",        6, 48 },   // WEAPON_FROSTBOW         = 6
    { "Splinter Stick",  2, 12 }    // WEAPON_SPLINTER_STICK   = 7
};

// =============================================================================
// Shared memory: create (Arbiter only)
// =============================================================================
// Creates /chrono_rift_shm, sizes it to sizeof(GameState), maps it, zero-fills
// it, and initializes every embedded synchronization primitive with the
// process-shared attribute. Returns NULL on any failure.
//
// We use shm_unlink first to clear any leftover segment from a previous crashed
// run — otherwise ftruncate on an existing segment may behave oddly.

GameState* shm_create()
{
    // Best-effort cleanup of any leftover segment.
    shm_unlink(SHM_NAME);

    // Create a fresh segment, owner read+write only.
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR | O_EXCL, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        // EEXIST shouldn't happen because we just unlinked, but handle it.
        fprintf(stderr, "[shm_create] shm_open failed: %s\n", strerror(errno));
        return NULL;
    }

    // Size the segment to hold exactly one GameState.
    if (ftruncate(fd, sizeof(GameState)) < 0) {
        fprintf(stderr, "[shm_create] ftruncate failed: %s\n", strerror(errno));
        close(fd);
        shm_unlink(SHM_NAME);
        return NULL;
    }

    // Map it into our address space, read+write, shared across processes.
    void* addr = mmap(NULL, sizeof(GameState),
                      PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    close(fd);   // file descriptor no longer needed once mapped
    if (addr == MAP_FAILED) {
        fprintf(stderr, "[shm_create] mmap failed: %s\n", strerror(errno));
        shm_unlink(SHM_NAME);
        return NULL;
    }

    // Zero out the entire region so every field starts in a known state.
    memset(addr, 0, sizeof(GameState));

    GameState* gs = static_cast<GameState*>(addr);

    // -- Initialize the three process-shared mutexes ---------------------------
    // PTHREAD_PROCESS_SHARED is mandatory because these mutexes will be
    // accessed by arbiter, hip, and asp — three separate processes.
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setpshared(&mattr, PTHREAD_PROCESS_SHARED);
    // Use a robust attr so a process crashing while holding the lock doesn't
    // freeze the others permanently (we'll handle EOWNERDEAD on lock).
    pthread_mutexattr_setrobust(&mattr, PTHREAD_MUTEX_ROBUST);

    pthread_mutex_init(&gs->state_mutex,    &mattr);
    pthread_mutex_init(&gs->artifact_mutex, &mattr);
    pthread_mutex_init(&gs->log_mutex,      &mattr);

    pthread_mutexattr_destroy(&mattr);

    // -- Initialize per-entity semaphores --------------------------------------
    // pshared = 1 because hip and asp will sem_wait on these while arbiter
    // sem_post's them. Initial value 0 — no entity starts with its turn ready.
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        sem_init(&gs->entities[i].turn_ready,       1, 0);
        sem_init(&gs->entities[i].action_submitted, 1, 0);
    }

    // -- Initial top-level state -----------------------------------------------
    gs->status              = GAME_RUNNING;
    gs->num_players         = 0;
    gs->num_enemies         = 0;
    gs->enemies_killed      = 0;
    gs->roll_seed           = 0;
    gs->arbiter_pid         = getpid();
    gs->hip_pid             = 0;
    gs->asp_pid             = 0;
    gs->active_entity_id    = -1;
    gs->turn_in_progress    = false;
    gs->weapon_dropped      = false;
    gs->dropped_weapon_id   = WEAPON_NONE;
    gs->dropped_by_entity   = -1;
    gs->eclipse_relic_introduced = false;
    gs->log_head            = 0;
    gs->log_count           = 0;

    // -- Mark all entity slots empty -------------------------------------------
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        gs->entities[i].id   = i;
        gs->entities[i].kind = KIND_NONE;
        gs->entities[i].alive = false;
    }

    // -- Initialize artifact table (Solar Core + Lunar Blade are FREE from the
    //    start; Eclipse Relic is ABSENT until picked up at runtime — Section 7)
    gs->artifacts[ART_SOLAR_CORE]    = { ARTIFACT_FREE,   -1, -1 };
    gs->artifacts[ART_LUNAR_BLADE]   = { ARTIFACT_FREE,   -1, -1 };
    gs->artifacts[ART_ECLIPSE_RELIC] = { ARTIFACT_ABSENT, -1, -1 };

    return gs;
}

// =============================================================================
// Shared memory: attach (HIP and ASP)
// =============================================================================
// Opens an *existing* segment with O_RDWR. We give the Arbiter ~5 seconds to
// create the segment first — useful when all three processes are launched
// nearly simultaneously by the user (./arbiter & ./hip & ./asp &).

GameState* shm_attach()
{
    int fd = -1;
    // Retry up to 50 times with 100ms sleep = 5 seconds total.
    for (int attempt = 0; attempt < 50; ++attempt) {
        fd = shm_open(SHM_NAME, O_RDWR, 0);
        if (fd >= 0) break;
        if (errno != ENOENT) {
            fprintf(stderr, "[shm_attach] shm_open failed: %s\n", strerror(errno));
            return NULL;
        }
        usleep(100000);   // 100 ms
    }
    if (fd < 0) {
        fprintf(stderr, "[shm_attach] timed out waiting for arbiter to create %s\n",
                SHM_NAME);
        return NULL;
    }

    void* addr = mmap(NULL, sizeof(GameState),
                      PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    close(fd);
    if (addr == MAP_FAILED) {
        fprintf(stderr, "[shm_attach] mmap failed: %s\n", strerror(errno));
        return NULL;
    }

    return static_cast<GameState*>(addr);
}

// =============================================================================
// Shared memory: detach (HIP and ASP at exit)
// =============================================================================
// Just unmap. Don't unlink — the Arbiter still owns the segment.

void shm_detach(GameState* gs)
{
    if (!gs) return;
    munmap(gs, sizeof(GameState));
}

// =============================================================================
// Shared memory: destroy (Arbiter at exit)
// =============================================================================
// Destroy synchronization primitives, unmap, and unlink the segment so the
// kernel reclaims it.

void shm_destroy(GameState* gs)
{
    if (!gs) return;

    // Best-effort destruction of primitives. Ignore errors because by the time
    // we get here the game is over and other processes may have already exited.
    pthread_mutex_destroy(&gs->state_mutex);
    pthread_mutex_destroy(&gs->artifact_mutex);
    pthread_mutex_destroy(&gs->log_mutex);
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        sem_destroy(&gs->entities[i].turn_ready);
        sem_destroy(&gs->entities[i].action_submitted);
    }

    munmap(gs, sizeof(GameState));
    shm_unlink(SHM_NAME);
}

// =============================================================================
// Action log: append a formatted line to the ring buffer
// =============================================================================
// Used by every process to record events visible in the UI ("Player 0 attacks
// Enemy 3 for 28 damage", "NPC 1 stunned for 3s", etc.). Thread-safe and
// process-safe: holds log_mutex for the duration of the write.
//
// The log is a fixed-size ring buffer. log_head is where the *next* write
// goes. log_count saturates at ACTION_LOG_LINES.

void log_action(GameState* gs, const char* fmt, ...)
{
    if (!gs || !fmt) return;

    // Format the message into a local buffer first so we hold the lock for
    // as little time as possible.
    char buf[ACTION_LOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[ACTION_LOG_LINE_LEN - 1] = '\0';   // guarantee null-termination

    // Acquire log mutex. If a previous holder died holding it, mark consistent.
    int rc = pthread_mutex_lock(&gs->log_mutex);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(&gs->log_mutex);
    } else if (rc != 0) {
        // Locking failed unrecoverably — drop the log message rather than crash.
        return;
    }

    // Write into the ring buffer slot pointed at by log_head.
    int slot = gs->log_head;
    strncpy(gs->log[slot].text, buf, ACTION_LOG_LINE_LEN - 1);
    gs->log[slot].text[ACTION_LOG_LINE_LEN - 1] = '\0';

    gs->log_head = (gs->log_head + 1) % ACTION_LOG_LINES;
    if (gs->log_count < ACTION_LOG_LINES) gs->log_count++;

    pthread_mutex_unlock(&gs->log_mutex);
}

// =============================================================================
// Name lookups (used by UI and log formatting)
// =============================================================================

const char* action_name(ActionType a)
{
    switch (a) {
        case ACT_NONE:             return "None";
        case ACT_ATTACK_STRIKE:    return "Strike";
        case ACT_ATTACK_EXHAUST:   return "Exhaust";
        case ACT_USE_WEAPON:       return "UseWeapon";
        case ACT_SWAP_IN:          return "SwapIn";
        case ACT_HEAL:             return "Heal";
        case ACT_SKIP:             return "Skip";
        case ACT_ULTIMATE:         return "Ultimate";
        case ACT_PICKUP_WEAPON:    return "PickUp";
        case ACT_LOCK_ARTIFACT:    return "LockArtifact";
        case ACT_RELEASE_ARTIFACT: return "ReleaseArtifact";
        default:                   return "Unknown";
    }
}

const char* weapon_name(int weapon_id)
{
    if (weapon_id < 0 || weapon_id >= MAX_WEAPON_TYPES) return "—";
    return WEAPON_TABLE[weapon_id].name;
}

const char* artifact_name(int artifact_idx)
{
    switch (artifact_idx) {
        case ART_SOLAR_CORE:    return "Solar Core";
        case ART_LUNAR_BLADE:   return "Lunar Blade";
        case ART_ECLIPSE_RELIC: return "Eclipse Relic";
        default:                return "Unknown Artifact";
    }
}
