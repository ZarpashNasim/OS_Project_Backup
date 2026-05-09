// =============================================================================
// actions.cpp — Action application
// =============================================================================
// Responsibilities:
//   * Apply Section 10 action effects (Strike, Exhaust, Use Weapon, Swap In,
//     Heal, Skip, Ultimate, plus utility actions Pickup / Lock / Release)
//   * Initialize entity stats from the roll-number seed
//   * Handle entity death: lock release, weapon drops, win/lose detection
//   * Deliver stun via SIGUSR1 to the target process
//
// Locking discipline:
//   * apply_action acquires gs->state_mutex for state mutations, then
//     releases it before sending signals.
//   * handle_entity_death is called WITH state_mutex held; it briefly
//     releases the mutex when calling artifact_release_all_for (which
//     locks artifact_mutex, and we never hold both at once).
// =============================================================================

#include "actions.h"
#include "shared.h"

#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

// -----------------------------------------------------------------------------
// Internal helpers
// -----------------------------------------------------------------------------

// Robust mutex lock with EOWNERDEAD recovery. Same helper as in artifacts.cpp.
static int robust_lock(pthread_mutex_t* m)
{
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(m);
        return 0;
    }
    return rc;
}

// Clear the actor's pending_* fields after the action has been consumed.
static void clear_pending(Entity& e)
{
    e.pending_action      = ACT_NONE;
    e.pending_target_id   = -1;
    e.pending_weapon_idx  = -1;
    e.pending_artifact    = -1;
}

// Generic: damage an entity's HP, clamped at 0.
// Caller holds gs->state_mutex.
static void deal_hp_damage(Entity& target, int amount)
{
    if (amount < 0) amount = 0;
    target.hp -= amount;
    if (target.hp < 0) target.hp = 0;
}

// Generic: damage an entity's stamina, clamped at 0.
static void deal_stamina_damage(Entity& target, int amount)
{
    if (amount < 0) amount = 0;
    target.stamina -= amount;
    if (target.stamina < 0) target.stamina = 0;
}

// Decide whether this attack should stun the target. Spec says "certain
// high-tier attacks can stun" but doesn't pin down which. Our rule:
//   - Ultimate ALWAYS stuns its targets
//   - UseWeapon stuns 25% of the time, deterministically via rand()
//   - Strike never stuns (basic attack)
//   - Exhaust never stuns
static bool roll_stun_chance(ActionType action)
{
    if (action == ACT_ULTIMATE)   return true;
    if (action == ACT_USE_WEAPON) return (rand() % 4) == 0;
    return false;
}

// Send SIGUSR1 to the target's owning process to deliver a stun.
// Sets entities[target].stunned and stun_started_at BEFORE the signal so
// the handler in the target process can read the flag.
//
// Caller does NOT hold any mutex when calling this — but we lock state_mutex
// briefly to write the stun fields atomically.
static void deliver_stun(GameState* gs, int target_id)
{
    if (target_id < 0 || target_id >= MAX_ENTITIES) return;

    pid_t target_pid = 0;
    if (robust_lock(&gs->state_mutex) == 0) {
        Entity& t = gs->entities[target_id];
        if (t.alive) {
            t.stunned         = true;
            t.stun_started_at = time(NULL);
            target_pid        = t.pid;
        }
        pthread_mutex_unlock(&gs->state_mutex);
    }

    if (target_pid > 0) {
        kill(target_pid, SIGUSR1);
    }
}

// =============================================================================
// Public: stamina depletion helper
// =============================================================================
void deplete_stamina(Entity& e, bool full)
{
    if (full) {
        e.stamina = 0;
    } else {
        e.stamina = e.max_stamina / 2;   // Skip = 50%
    }
}

// =============================================================================
// Public: stat initialization (Section 10)
// =============================================================================

void init_player_stats(Entity& e, uint64_t roll, int num_players)
{
    if (num_players < 1) num_players = 1;
    if (num_players > MAX_PLAYERS) num_players = MAX_PLAYERS;

    int roll_lo10 = (int)(roll % 10);
    int rand_hp   = 100 + (rand() % 901);   // [100, 1000]

    e.kind         = KIND_PLAYER;
    e.alive        = true;
    e.hp           = (int)roll + rand_hp;
    e.max_hp       = e.hp;
    e.damage       = roll_lo10 + 10;
    e.speed        = 100 / num_players;
    e.max_stamina  = PLAYER_MAX_STAMINA;
    e.stamina      = 0;
    e.stunned      = false;
    e.stun_started_at = 0;
    e.picked_up_weapon = false;

    inventory_init(e);
    clear_pending(e);
}

void init_enemy_stats(Entity& e, uint64_t roll)
{
    int roll_lo100 = (int)(roll % 100);
    int second_last_digit = (int)((roll / 10) % 10);
    int rand_hp    = 50 + (rand() % 151);   // [50, 200]
    int rand_speed = 10 + (rand() % 21);    // [10, 30]

    e.kind         = KIND_ENEMY;
    e.alive        = true;
    e.hp           = roll_lo100 + rand_hp;
    e.max_hp       = e.hp;
    e.damage       = second_last_digit + 10;
    e.speed        = rand_speed;
    e.max_stamina  = ENEMY_MAX_STAMINA;
    e.stamina      = 0;
    e.stunned      = false;
    e.stun_started_at = 0;
    e.picked_up_weapon = false;

    inventory_init(e);
    clear_pending(e);
}

// =============================================================================
// Public: handle_entity_death
// =============================================================================
// Called when an entity's HP reaches 0. Caller holds gs->state_mutex.
//
// Effects:
//   * Mark entity dead, kind = NONE
//   * Increment enemies_killed if it was an enemy
//   * Release any artifacts the entity held
//   * Possibly drop a weapon (Section 6)
//   * Check win condition (10 enemies killed) / lose condition (all players)
//
// Returns true if a game-end condition is now satisfied.

bool handle_entity_death(GameState* gs, int dead_id)
{
    if (dead_id < 0 || dead_id >= MAX_ENTITIES) return false;

    Entity& d = gs->entities[dead_id];
    if (!d.alive) return false;   // already handled

    EntityKind kind_was_enemy = d.kind;
    int dropped_weapon = WEAPON_NONE;

    // Section 6: enemies that picked up a weapon don't drop one on death.
    if (d.kind == KIND_ENEMY && !d.picked_up_weapon) {
        // 50% drop chance on enemy death. Pick a random weapon type weighted
        // toward smaller weapons (Splinter Sticks dropping more often
        // produces interesting fragmentation).
        if ((rand() % 2) == 0) {
            // Skip Solar Core / Lunar Blade — those are unique artifacts.
            static const int droppable[] = {
                WEAPON_IRON_HALBERD, WEAPON_VENOM_DAGGER, WEAPON_THUNDERSTAFF,
                WEAPON_OBSIDIAN_AXE, WEAPON_FROSTBOW,     WEAPON_SPLINTER_STICK
            };
            int n = sizeof(droppable) / sizeof(droppable[0]);
            dropped_weapon = droppable[rand() % n];
        }
    }

    d.alive = false;
    d.kind  = KIND_NONE;
    d.hp    = 0;
    d.stamina = 0;
    d.stunned = false;

    if (kind_was_enemy == KIND_ENEMY) {
        gs->enemies_killed++;
    }

    if (dropped_weapon != WEAPON_NONE) {
        gs->weapon_dropped     = true;
        gs->dropped_weapon_id  = dropped_weapon;
        gs->dropped_by_entity  = dead_id;
        log_action(gs, "Entity %d dropped %s", dead_id, weapon_name(dropped_weapon));
    }

    // Release artifacts. We must NOT hold state_mutex while calling
    // artifact_release_all_for (it locks artifact_mutex; lock-order matters).
    pthread_mutex_unlock(&gs->state_mutex);
    int freed = artifact_release_all_for(gs, dead_id);
    if (freed > 0) {
        log_action(gs, "Entity %d released %d artifact(s) on death", dead_id, freed);
    }
    robust_lock(&gs->state_mutex);

    // Now check game-end conditions.
    bool any_player_alive = false;
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        if (gs->entities[i].kind == KIND_PLAYER && gs->entities[i].alive) {
            any_player_alive = true; break;
        }
    }

    if (!any_player_alive) {
        gs->status = GAME_LOST;
        log_action(gs, "ALL PLAYERS DEAD - GAME OVER");
        return true;
    }
    if (gs->enemies_killed >= WIN_KILL_COUNT) {
        gs->status = GAME_WON;
        log_action(gs, "WIN! %d enemies killed", gs->enemies_killed);
        return true;
    }
    return false;
}

// =============================================================================
// Public: apply_action — the main entry point
// =============================================================================

ActionResult apply_action(GameState* gs, int actor_id)
{
    ActionResult r;
    memset(&r, 0, sizeof(r));
    r.target_killed_id     = -1;
    r.ultimate_attacker_id = -1;
    r.end_status           = GAME_RUNNING;

    if (!gs || actor_id < 0 || actor_id >= MAX_ENTITIES) return r;

    bool need_to_stun_target = false;
    int  stun_target_id      = -1;

    // ---- Acquire state mutex for the mutation section ----------------------
    if (robust_lock(&gs->state_mutex) != 0) return r;

    Entity& actor = gs->entities[actor_id];
    if (!actor.alive) {
        clear_pending(actor);
        pthread_mutex_unlock(&gs->state_mutex);
        return r;
    }

    ActionType act = actor.pending_action;
    int target_id  = actor.pending_target_id;
    int weapon_idx = actor.pending_weapon_idx;
    int artifact_i = actor.pending_artifact;

    // Helper to fetch a target Entity safely.
    Entity* target = NULL;
    if (target_id >= 0 && target_id < MAX_ENTITIES) {
        Entity& t = gs->entities[target_id];
        if (t.alive) target = &t;
    }

    switch (act) {

    // -----------------------------------------------------------------------
    case ACT_ATTACK_STRIKE: {
        if (!target) break;
        deal_hp_damage(*target, actor.damage);
        log_action(gs, "Entity %d Strikes %d for %d (HP %d/%d)",
                   actor_id, target_id, actor.damage,
                   target->hp, target->max_hp);
        deplete_stamina(actor, true);
        r.action_was_valid = true;
        if (target->hp == 0) {
            r.target_was_killed = true;
            r.target_killed_id  = target_id;
        }
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_ATTACK_EXHAUST: {
        if (!target) break;
        deal_stamina_damage(*target, actor.damage);
        log_action(gs, "Entity %d Exhausts %d for %d (Stamina %d/%d)",
                   actor_id, target_id, actor.damage,
                   target->stamina, target->max_stamina);
        deplete_stamina(actor, true);
        r.action_was_valid = true;
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_USE_WEAPON: {
        if (!target) break;
        int wstart = -1, wlen = 0;
        int wid = inventory_weapon_at(actor, weapon_idx, &wstart, &wlen);
        if (wid == WEAPON_NONE) {
            log_action(gs, "Entity %d UseWeapon: no weapon at slot %d",
                       actor_id, weapon_idx);
            // Action was invalid — but we still drain stamina (turn lost).
            deplete_stamina(actor, true);
            break;
        }
        int dmg = WEAPON_TABLE[wid].damage;
        deal_hp_damage(*target, dmg);
        log_action(gs, "Entity %d uses %s on %d for %d (HP %d/%d)",
                   actor_id, WEAPON_TABLE[wid].name, target_id, dmg,
                   target->hp, target->max_hp);
        deplete_stamina(actor, true);
        r.action_was_valid = true;
        if (target->hp == 0) {
            r.target_was_killed = true;
            r.target_killed_id  = target_id;
        }
        if (roll_stun_chance(act)) {
            need_to_stun_target = true;
            stun_target_id      = target_id;
            r.stun_was_delivered = true;
            log_action(gs, "  -> %d stunned for %ds", target_id, STUN_DURATION_SEC);
        }
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_SWAP_IN: {
        // Section 6: Swap In moves a weapon from long-term storage into
        // primary inventory; the weapon CANNOT be used the same turn;
        // depletes stamina to 0.
        InventoryResult ir = inventory_swap_in(actor, weapon_idx);
        if (ir.success) {
            log_action(gs, "Entity %d swapped in weapon at LTS[%d] (placed slot %d, evicted %d)",
                       actor_id, weapon_idx, ir.placed_at_slot, ir.num_evicted);
            r.action_was_valid = true;
        } else {
            log_action(gs, "Entity %d swap-in FAILED (lts[%d] invalid or no room)",
                       actor_id, weapon_idx);
        }
        deplete_stamina(actor, true);   // turn consumed regardless
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_HEAL: {
        int heal_amt = actor.max_hp / 10;
        if (heal_amt < 1) heal_amt = 1;
        actor.hp += heal_amt;
        if (actor.hp > actor.max_hp) actor.hp = actor.max_hp;
        log_action(gs, "Entity %d Heals +%d (HP %d/%d)",
                   actor_id, heal_amt, actor.hp, actor.max_hp);
        deplete_stamina(actor, true);
        r.action_was_valid = true;
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_SKIP: {
        log_action(gs, "Entity %d Skips turn", actor_id);
        deplete_stamina(actor, false);   // 50%
        r.action_was_valid = true;
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_ULTIMATE: {
        // Eligibility: must hold both Solar Core + Lunar Blade.
        // We release the state mutex briefly to consult artifact table.
        pthread_mutex_unlock(&gs->state_mutex);
        bool eligible = artifact_holds_solar_and_lunar(gs, actor_id);
        robust_lock(&gs->state_mutex);

        if (!eligible) {
            log_action(gs, "Entity %d Ultimate denied (need Solar + Lunar)",
                       actor_id);
            // Treat as Skip — preserve stamina at 50% so they can try again.
            deplete_stamina(actor, false);
            break;
        }

        // Apply massive AoE damage to all alive enemies and stun them.
        // (Section 8 only specifies the ASP pause; the actual damage is a
        // design choice. We use 200 damage as a high-tier attack.)
        const int ULT_DAMAGE = 200;
        int hit = 0;
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            Entity& e = gs->entities[i];
            if (e.alive && e.kind == KIND_ENEMY) {
                deal_hp_damage(e, ULT_DAMAGE);
                hit++;
                // Mark them stunned in shared memory; the SIGSTOP to ASP
                // handles their actual execution halt for 10s.
                e.stunned = true;
                e.stun_started_at = time(NULL);
                if (e.hp == 0) {
                    // Death handling deferred until after the loop to avoid
                    // mutating during iteration ambiguity. We'll re-scan.
                }
            }
        }
        log_action(gs, "Entity %d UNLEASHES ULTIMATE on %d enemies for %d each",
                   actor_id, hit, ULT_DAMAGE);
        deplete_stamina(actor, true);

        r.action_was_valid    = true;
        r.ultimate_triggered  = true;
        r.ultimate_attacker_id = actor_id;
        r.stun_was_delivered  = true;   // ASP-wide via SIGSTOP

        // Process any kills caused by the ultimate.
        for (int i = 0; i < MAX_ENTITIES; ++i) {
            Entity& e = gs->entities[i];
            if (e.kind == KIND_ENEMY && e.hp == 0 && e.alive) {
                bool ended = handle_entity_death(gs, i);
                if (ended) {
                    r.game_ended = true;
                    r.end_status = gs->status;
                }
            }
        }
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_PICKUP_WEAPON: {
        // Pick up the weapon currently flagged as gs->weapon_dropped.
        if (!gs->weapon_dropped) {
            log_action(gs, "Entity %d Pickup: no weapon available", actor_id);
            deplete_stamina(actor, true);
            break;
        }
        int wid = gs->dropped_weapon_id;
        InventoryResult ir = inventory_pickup(actor, wid);
        if (ir.success) {
            log_action(gs, "Entity %d picked up %s (slot %d, evicted %d)",
                       actor_id, weapon_name(wid),
                       ir.placed_at_slot, ir.num_evicted);
            gs->weapon_dropped    = false;
            gs->dropped_weapon_id = WEAPON_NONE;
            gs->dropped_by_entity = -1;
            if (actor.kind == KIND_ENEMY) actor.picked_up_weapon = true;
            r.action_was_valid = true;
        } else {
            log_action(gs, "Entity %d pickup FAILED (no room)", actor_id);
        }
        deplete_stamina(actor, true);
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_LOCK_ARTIFACT: {
        // Try to acquire the artifact. Drop state_mutex first to respect lock
        // ordering (state_mutex never held while taking artifact_mutex).
        pthread_mutex_unlock(&gs->state_mutex);
        ArtifactLockResult lr = artifact_try_lock(gs, artifact_i, actor_id);
        robust_lock(&gs->state_mutex);

        switch (lr) {
            case ART_LOCK_OK:
                log_action(gs, "Entity %d locked %s",
                           actor_id, artifact_name(artifact_i));
                r.action_was_valid = true;
                break;
            case ART_LOCK_BLOCKED:
                log_action(gs, "Entity %d blocked on %s",
                           actor_id, artifact_name(artifact_i));
                break;
            case ART_LOCK_ABSENT:
                log_action(gs, "Entity %d: %s not yet introduced",
                           actor_id, artifact_name(artifact_i));
                break;
            case ART_LOCK_ALREADY_OWN:
                r.action_was_valid = true;
                break;
            default:
                break;
        }
        deplete_stamina(actor, true);
        break;
    }

    // -----------------------------------------------------------------------
    case ACT_RELEASE_ARTIFACT: {
        pthread_mutex_unlock(&gs->state_mutex);
        bool was_held = artifact_release(gs, artifact_i, actor_id);
        robust_lock(&gs->state_mutex);

        if (was_held) {
            log_action(gs, "Entity %d released %s",
                       actor_id, artifact_name(artifact_i));
            r.action_was_valid = true;
        } else {
            log_action(gs, "Entity %d release: not holding %s",
                       actor_id, artifact_name(artifact_i));
        }
        deplete_stamina(actor, true);
        break;
    }

    // -----------------------------------------------------------------------
    default:
        // Unknown action — treat as Skip so the game doesn't deadlock.
        log_action(gs, "Entity %d submitted unknown action %d, treating as Skip",
                   actor_id, (int)act);
        deplete_stamina(actor, false);
        break;
    }

    // ---- Death side-effects of single-target attacks -----------------------
    if (r.target_was_killed) {
        bool ended = handle_entity_death(gs, r.target_killed_id);
        if (ended) {
            r.game_ended = true;
            r.end_status = gs->status;
        }
    }

    // ---- Clear pending fields and unlock -----------------------------------
    clear_pending(actor);
    pthread_mutex_unlock(&gs->state_mutex);

    // ---- Stun delivery happens AFTER unlocking -----------------------------
    // Signal delivery should not happen with a mutex held, to avoid the
    // signal handler's nanosleep blocking other threads waiting on the lock.
    if (need_to_stun_target && stun_target_id >= 0) {
        deliver_stun(gs, stun_target_id);
    }

    return r;
}
