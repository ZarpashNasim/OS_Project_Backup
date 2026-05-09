// =============================================================================
// shared.h — Chrono Rift core data definitions
// =============================================================================
// This header defines every data structure that lives in the shared memory
// segment, plus all game-wide constants. It has NO dependencies on any other
// project file. Every process (arbiter, hip, asp) includes this header.
//
// Key design points:
//   * The GameState struct is the *entire* shared memory layout. A pointer
//     returned by mmap() is cast to GameState* and that's it.
//   * All synchronization primitives (mutexes, semaphores) live INSIDE the
//     GameState struct so they reside in shared memory and are visible to
//     every process.
//   * No pipes are used anywhere — only shared memory + signals + semaphores.
// =============================================================================

#ifndef CHRONO_RIFT_SHARED_H
#define CHRONO_RIFT_SHARED_H

#include <pthread.h>
#include <semaphore.h>
#include <sys/types.h>
#include <stdint.h>

// -----------------------------------------------------------------------------
// Project-wide constants
// -----------------------------------------------------------------------------

// Name of the POSIX shared memory object (passed to shm_open).
// Leading slash is required by POSIX.
#define SHM_NAME "/chrono_rift_shm"

// Hard limits chosen from the project spec.
#define MAX_PLAYERS         4    // Section 10: party of 1–4 players
#define MAX_ENEMIES         9    // Section 10: 2–9 enemies on screen
#define MAX_ENTITIES        (MAX_PLAYERS + MAX_ENEMIES)
#define INVENTORY_SLOTS     20   // Section 6: linear array of 20 slots
#define LONG_TERM_SLOTS     64   // generous storage size for swapped-out weapons
#define MAX_WEAPON_TYPES    8    // see WEAPON_TABLE below
#define ACTION_LOG_LINES    64   // ring buffer for the on-screen action log
#define ACTION_LOG_LINE_LEN 96   // max characters per log line
#define WIN_KILL_COUNT      10   // Section 10: kill 10 enemies to win

// Stamina maxima from Section 10.
#define PLAYER_MAX_STAMINA  100
#define ENEMY_MAX_STAMINA   150

// Stun lasts exactly 3 seconds (Section 5).
#define STUN_DURATION_SEC   3

// Ultimate Ability freezes ASP for 10 seconds (Section 8).
#define ULTIMATE_PAUSE_SEC  10

// NPC turn timeout (Section 8): if ASP doesn't submit a move in 3 seconds
// the Arbiter records "Skip".
#define NPC_TURN_TIMEOUT_SEC 3

// Scheduler tick. Every tick, every entity gains `speed` stamina.
// 100 ms feels responsive without burning CPU.
#define SCHEDULER_TICK_MS   100

// -----------------------------------------------------------------------------
// Custom signals
// -----------------------------------------------------------------------------
// We layer game events on top of standard POSIX signals.
//   SIGUSR1 — Stun. The signal handler in the receiving process sleeps 3s.
//   SIGUSR2 — "It's your turn" wake-up signal (used between Arbiter and ASP/HIP
//             only when needed; most turn coordination uses semaphores).
//   SIGSTOP / SIGCONT — Ultimate Ability freeze of the entire ASP process.
//   SIGALRM — Used by Arbiter to time the 10-second Ultimate window and the
//             3-second NPC turn timeout.
//   SIGTERM — Quit condition. HIP sends this to Arbiter when the player quits.

// -----------------------------------------------------------------------------
// Enumerations
// -----------------------------------------------------------------------------

// What kind of entity occupies a slot in GameState::entities[].
enum EntityKind {
    KIND_NONE   = 0,    // empty slot
    KIND_PLAYER = 1,
    KIND_ENEMY  = 2
};

// Every action a player or NPC can submit on their turn.
// Sections 10 (Actions: Player) and 10 (Actions: Enemies).
enum ActionType {
    ACT_NONE          = 0,
    ACT_ATTACK_STRIKE = 1,   // damages target HP, stamina -> 0
    ACT_ATTACK_EXHAUST= 2,   // damages target stamina, attacker stamina -> 0
    ACT_USE_WEAPON    = 3,   // attack with inventory weapon
    ACT_SWAP_IN       = 4,   // bring weapon from long-term storage
    ACT_HEAL          = 5,   // +10% HP
    ACT_SKIP          = 6,   // skip turn, stamina -> 50%
    ACT_ULTIMATE      = 7,   // requires both Solar Core + Lunar Blade
    ACT_PICKUP_WEAPON = 8,   // pick up a dropped weapon
    ACT_LOCK_ARTIFACT = 9,   // request to lock an exclusive artifact
    ACT_RELEASE_ARTIFACT = 10// release an exclusive artifact
};

// Static weapon definitions. Indices 0..7 line up with WEAPON_TABLE below.
enum WeaponId {
    WEAPON_NONE          = -1,
    WEAPON_SOLAR_CORE    = 0,
    WEAPON_LUNAR_BLADE   = 1,
    WEAPON_IRON_HALBERD  = 2,
    WEAPON_VENOM_DAGGER  = 3,
    WEAPON_THUNDERSTAFF  = 4,
    WEAPON_OBSIDIAN_AXE  = 5,
    WEAPON_FROSTBOW      = 6,
    WEAPON_SPLINTER_STICK= 7
};

// Game-completion states.
enum GameStatus {
    GAME_RUNNING = 0,
    GAME_WON     = 1,   // 10 enemies killed
    GAME_LOST    = 2,   // all players dead
    GAME_QUIT    = 3    // SIGTERM received
};

// Status of a global artifact in the resource table.
enum ArtifactState {
    ARTIFACT_ABSENT = 0,   // not yet introduced (Eclipse Relic before pickup)
    ARTIFACT_FREE   = 1,   // available to lock
    ARTIFACT_HELD   = 2    // currently locked by some entity
};

// Indices into GameState::artifacts[].
enum ArtifactSlot {
    ART_SOLAR_CORE   = 0,
    ART_LUNAR_BLADE  = 1,
    ART_ECLIPSE_RELIC= 2,
    ART_COUNT        = 3
};

// -----------------------------------------------------------------------------
// Static weapon table (Section 10)
// -----------------------------------------------------------------------------

struct WeaponDef {
    const char* name;
    int slot_size;   // contiguous inventory slots required
    int damage;      // damage when used
};

// Defined in shared.cpp; declared here so every TU can read it.
extern const WeaponDef WEAPON_TABLE[MAX_WEAPON_TYPES];

// -----------------------------------------------------------------------------
// Per-entity state
// -----------------------------------------------------------------------------
//
// One of these lives in shared memory for every active player or NPC.
// Both players and enemies share the same struct — a `kind` field discriminates.

struct Entity {
    int  id;                 // unique id (0..MAX_ENTITIES-1)
    EntityKind kind;         // PLAYER, ENEMY, or NONE (slot empty)
    bool alive;              // false once HP <= 0 (slot is then freed)

    int  hp;                 // current hit points
    int  max_hp;             // starting hp (used for Heal: +10% of max)
    int  damage;             // base damage
    int  speed;              // stamina gained per tick
    int  stamina;            // current stamina, in [0, max_stamina]
    int  max_stamina;        // 100 for players, 150 for enemies

    pid_t pid;               // owning process pid (HIP for players, ASP for enemies)
    pthread_t tid_marker;    // not strictly needed across processes, kept for debug

    // Inventory: 20 slots. Two parallel arrays:
    //   inventory_type[i]     = WeaponId at slot i, or WEAPON_NONE if empty
    //   inventory_instance[i] = instance counter — two adjacent cells belong to
    //                           the same weapon iff BOTH type AND instance match
    //
    // Why two arrays? Two adjacent weapons of the same type (e.g. two Splinter
    // Sticks at slots 10-11 and 12-13) need to be distinguishable from a single
    // wider weapon. The type alone is ambiguous; the (type, instance) pair is
    // unique. `next_instance_id` is a per-entity counter that supplies fresh
    // instance values on each pickup.
    int inventory_type[INVENTORY_SLOTS];
    int inventory_instance[INVENTORY_SLOTS];
    int next_instance_id;

    // Long-term storage: simple list of WeaponIds. Order doesn't matter.
    int long_term[LONG_TERM_SLOTS];
    int long_term_count;

    // Stun bookkeeping. Stun is delivered via SIGUSR1; the handler does the
    // sleeping. We mirror state here so the renderer can display "STUNNED".
    bool   stunned;
    time_t stun_started_at;  // wall-clock seconds when stun began

    // Section 6: "If an NPC holds a weapon, the weapon will not be dropped
    // when it dies." This flag tracks whether THIS enemy picked up a weapon
    // from a previous drop. If true, no new weapon drops when this enemy dies.
    bool picked_up_weapon;

    // Pending action submitted by the owner thread. Reads by the Arbiter,
    // resets to ACT_NONE after the Arbiter consumes it.
    ActionType pending_action;
    int pending_target_id;   // entity id targeted by the action (if applicable)
    int pending_weapon_idx;  // inventory slot of weapon used / picked up
    int pending_artifact;    // ART_SOLAR_CORE / ART_LUNAR_BLADE / ART_ECLIPSE_RELIC

    // Per-entity semaphore: posted by Arbiter to tell this entity "your turn".
    // Each owner thread waits on this. Lives in shared memory because the
    // posting process != the waiting process.
    sem_t turn_ready;        // initialized with sem_init(..., pshared=1, 0)
    sem_t action_submitted;  // owner posts when pending_action is filled
};

// -----------------------------------------------------------------------------
// Artifact / global resource table (Section 7)
// -----------------------------------------------------------------------------

struct ArtifactRecord {
    ArtifactState state;     // ABSENT / FREE / HELD
    int holder_id;           // entity id of holder, or -1 if free
    int waiter_id;           // an entity currently waiting (for deadlock detection)
};

// -----------------------------------------------------------------------------
// Action log (Section 9 — visible in the UI)
// -----------------------------------------------------------------------------

struct ActionLogEntry {
    char text[ACTION_LOG_LINE_LEN];
};

// -----------------------------------------------------------------------------
// The full shared memory layout
// -----------------------------------------------------------------------------
//
// Exactly one instance lives in /chrono_rift_shm. Every process attaches to it.
// All synchronization primitives are embedded so they're shared automatically.

struct GameState {
    // ---- Top-level game lifecycle ------------------------------------------
    GameStatus status;       // RUNNING / WON / LOST / QUIT
    int  num_players;        // 1..4 chosen by player at startup
    int  num_enemies;        // 2..9 chosen randomly per run
    int  enemies_killed;     // counts toward WIN_KILL_COUNT
    uint64_t roll_seed;      // student roll number used for srand()

    // PIDs of the three processes. Filled in as each process attaches so that
    // signals (kill(pid, SIGUSR1) etc.) can be delivered between them.
    pid_t arbiter_pid;
    pid_t hip_pid;
    pid_t asp_pid;

    // ---- Turn coordination -------------------------------------------------
    // The Arbiter sets `active_entity_id` when it's someone's turn, then posts
    // entities[active_entity_id].turn_ready. The owner thread (in HIP or ASP)
    // wakes, captures input or makes an AI decision, fills pending_action, and
    // posts entities[active_entity_id].action_submitted. Arbiter wakes from
    // its own sem_timedwait on action_submitted and applies the action.
    int  active_entity_id;
    bool turn_in_progress;

    // ---- Entities ----------------------------------------------------------
    Entity entities[MAX_ENTITIES];

    // ---- Global artifacts (Section 7) --------------------------------------
    ArtifactRecord artifacts[ART_COUNT];

    // Dropped weapon (Section 6 — when an enemy dies a weapon may drop and the
    // active player gets first refusal; if they decline, an enemy auto-picks).
    bool   weapon_dropped;
    int    dropped_weapon_id;
    int    dropped_by_entity; // for logging

    // Eclipse Relic (Section 7) — introduced dynamically. We track whether it
    // has been picked up at least once (i.e. is now "in the pool").
    bool eclipse_relic_introduced;

    // ---- Action log (ring buffer) ------------------------------------------
    ActionLogEntry log[ACTION_LOG_LINES];
    int log_head;            // index of next slot to write
    int log_count;           // total number of valid entries (capped at ACTION_LOG_LINES)

    // ---- Synchronization ---------------------------------------------------
    // One big mutex protecting most reads/writes of game state. We use a
    // process-shared pthread_mutex_t. For finer-grained locking we add a
    // separate mutex for the artifact table only — that lets the deadlock
    // detector inspect artifacts without blocking the main scheduler.
    pthread_mutex_t state_mutex;     // protects entities, log, lifecycle fields
    pthread_mutex_t artifact_mutex;  // protects artifacts[] and dropped_weapon_*
    pthread_mutex_t log_mutex;       // protects the action log ring buffer

    // Semaphore the Arbiter waits on to learn that the active entity has
    // submitted its action. Posted by HIP/ASP after writing pending_action.
    // Per-entity copies live inside Entity::action_submitted as well so the
    // Arbiter can use sem_timedwait on the right one for the NPC timeout.
};

// -----------------------------------------------------------------------------
// Shared-memory helpers (defined in shared.cpp)
// -----------------------------------------------------------------------------

// Create the shared memory segment, size it, map it, and zero-initialize it.
// Used by the Arbiter on startup. Returns NULL on failure.
GameState* shm_create();

// Attach to an already-created shared memory segment. Used by HIP and ASP.
// Spins for up to ~5 seconds waiting for the Arbiter to create it.
GameState* shm_attach();

// Unmap and (optionally) unlink the shared memory segment.
// Only the Arbiter unlinks; HIP/ASP just detach.
void shm_detach(GameState* gs);
void shm_destroy(GameState* gs);

// Convenience: append a line to the action log (handles its own locking).
void log_action(GameState* gs, const char* fmt, ...);

// Convenience: human-readable name of an action / weapon / artifact.
const char* action_name(ActionType a);
const char* weapon_name(int weapon_id);
const char* artifact_name(int artifact_idx);

#endif // CHRONO_RIFT_SHARED_H
