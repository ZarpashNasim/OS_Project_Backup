// =============================================================================
// inventory.h — 20-slot weapon inventory allocator (Section 6)
// =============================================================================
// Pure logic module. No threading, no signals, no shared-memory machinery
// beyond reading/writing fields of an Entity struct passed in by reference.
//
// The caller (actions.cpp / arbiter.cpp) is responsible for holding the
// state_mutex while invoking these functions — they do NOT lock anything.
//
// Public operations:
//   inventory_pickup     — try to place a weapon, swapping out if needed
//   inventory_swap_in    — bring a weapon from long-term storage into primary
//   inventory_use_weapon — find and identify the weapon at a given slot
//   inventory_remove_at  — remove a weapon currently held in primary inventory
//
// Section 6 rules implemented here:
//   * 20-slot linear array
//   * First-fit placement
//   * "Out of Space Scenario": swap minimum number of weapons to long-term
//     storage so the new weapon fits in a contiguous block
//   * Long-term storage retrieval triggers same protocol if primary is full
// =============================================================================

#ifndef CHRONO_RIFT_INVENTORY_H
#define CHRONO_RIFT_INVENTORY_H

#include "shared.h"

// Result of an inventory operation. Tells the caller what happened so the
// action log and turn logic can react accordingly.
struct InventoryResult {
    bool success;            // did the weapon end up where it needed to?
    int  placed_at_slot;     // first slot index of placed weapon, or -1
    int  num_evicted;        // how many weapons were swapped to long-term
    int  evicted_ids[INVENTORY_SLOTS / 2]; // weapon ids that got evicted
};

// Try to place `weapon_id` into the entity's primary inventory.
// If a contiguous block of WEAPON_TABLE[weapon_id].slot_size free slots
// already exists, the weapon goes there with no evictions. Otherwise,
// the smallest set of existing weapons whose removal frees a contiguous
// block of the right size is moved to long_term storage. If long-term
// storage is also full, the operation fails (success=false).
InventoryResult inventory_pickup(Entity& e, int weapon_id);

// Swap a weapon FROM long-term storage TO primary inventory. The weapon
// at long_term[lts_index] is removed from long-term and placed in primary
// using the same allocation rules as inventory_pickup. Returns the same
// kind of result.
//
// IMPORTANT (Section 6): the caller is responsible for enforcing that the
// player cannot USE this weapon on the same turn — this function only does
// the bookkeeping. The action layer drains the player's stamina to 0.
InventoryResult inventory_swap_in(Entity& e, int lts_index);

// Identify which weapon (if any) is held in the cell at `slot`. If multiple
// adjacent cells hold the same weapon id, this returns that weapon id and,
// via *start_slot_out and *length_out, the bounds of the weapon. Returns
// WEAPON_NONE if the cell is empty.
int inventory_weapon_at(const Entity& e, int slot,
                        int* start_slot_out = nullptr,
                        int* length_out     = nullptr);

// Remove the weapon at `slot` from primary inventory. Slots become 0
// (WEAPON_NONE). Used internally by swap_in (to make room) and by future
// game logic if a weapon ever gets destroyed. Returns true if a weapon
// was removed.
bool inventory_remove_at(Entity& e, int slot);

// Add a weapon directly to long-term storage (used by the eviction logic
// inside inventory_pickup). Returns false if long-term storage is full.
bool inventory_add_to_long_term(Entity& e, int weapon_id);

// Remove the weapon at long_term[lts_index] from long-term storage by
// swapping with the last element. Used by inventory_swap_in.
void inventory_remove_from_long_term(Entity& e, int lts_index);

// Initialize all 20 inventory slots to WEAPON_NONE and clear long-term
// storage. Called once per entity when the entity is spawned.
void inventory_init(Entity& e);

#endif // CHRONO_RIFT_INVENTORY_H
