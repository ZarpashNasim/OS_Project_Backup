// =============================================================================
// actions.h — Action application layer
// =============================================================================
// This module is responsible for the SECOND HALF of every turn: converting a
// pending action (already submitted by HIP or ASP via shared memory) into
// concrete changes to the game state.
//
// The first half — choosing the active entity, posting turn_ready, waiting
// for action_submitted — happens in the scheduler. The action layer is
// invoked by the scheduler after action_submitted is signaled.
//
// Responsibilities:
//   * Apply damage / healing / stamina effects per Section 10's action table
//   * Validate actions (e.g., Use Weapon requires the weapon to exist)
//   * Detect entity death and trigger:
//       - Lock release (artifacts)
//       - Weapon drop (if eligible)
//       - Win/Lose condition checks
//   * Deliver stun via SIGUSR1 to the target process (Section 5)
//   * Trigger Ultimate Ability and signal the Arbiter to pause ASP (Section 8)
//
// Locking:
//   apply_action() expects the caller to NOT hold gs->state_mutex. It
//   acquires the mutex internally for the data-mutation steps and releases
//   it before sending signals (signal delivery should never happen with a
//   mutex held — risk of priority inversion).
//
// Dependencies: shared.h, inventory.h, artifacts.h.
// =============================================================================

#ifndef CHRONO_RIFT_ACTIONS_H
#define CHRONO_RIFT_ACTIONS_H

#include "shared.h"
#include "inventory.h"
#include "artifacts.h"

// Result of applying an action — communicates side-effects back to the
// scheduler. The scheduler uses this to know e.g. "ASP must be paused for
// 10 seconds" (Ultimate triggered) or "the game ended".
struct ActionResult {
    bool   action_was_valid;          // false = action rejected, turn lost anyway
    bool   target_was_killed;         // true if this action killed the target
    bool   ultimate_triggered;        // true if scheduler must SIGSTOP asp + alarm 10s
    bool   stun_was_delivered;        // true if a SIGUSR1 was sent to target
    int    target_killed_id;          // entity id of the kill, or -1
    int    ultimate_attacker_id;      // entity id of the ultimate caster, or -1
    bool   game_ended;                // true if win or lose condition met this action
    GameStatus end_status;            // GAME_WON / GAME_LOST / GAME_RUNNING
};

// Apply the pending action of `actor_id` to the game state.
// Reads pending_action / pending_target_id / pending_weapon_idx / pending_artifact
// from gs->entities[actor_id]. After applying, clears those fields.
//
// Caller (the scheduler) must NOT hold gs->state_mutex. This function
// handles its own locking.
ActionResult apply_action(GameState* gs, int actor_id);

// Convenience: stamina depletion helper. Used both by Skip (50%) and by
// other actions that drain to zero. Caller must hold gs->state_mutex.
void deplete_stamina(Entity& e, bool full);

// Initialize entity stats (HP, damage, speed, max_stamina) per Section 10.
// Called once per entity at game start. Caller must hold gs->state_mutex.
//
// Roll-number-derived rules from Section 10:
//   PLAYER:  HP = roll + rand(100..1000);  Damage = (roll % 10) + 10
//            Speed = 100 / num_players;    MaxStamina = 100
//   ENEMY:   HP = (roll % 100) + rand(50..200);  Damage = ((roll/10) % 10) + 10
//            Speed = rand(10..30);                MaxStamina = 150
void init_player_stats(Entity& e, uint64_t roll, int num_players);
void init_enemy_stats (Entity& e, uint64_t roll);

// Apply the death side-effects of an entity that just hit 0 HP. Frees
// any artifacts it held, records the kill, possibly drops a weapon.
// Returns true if game-end conditions are now met. Caller must hold
// gs->state_mutex on entry; the function may briefly release-then-reacquire
// it when calling artifact_release_all_for to avoid lock-order issues.
bool handle_entity_death(GameState* gs, int dead_entity_id);

#endif // CHRONO_RIFT_ACTIONS_H
