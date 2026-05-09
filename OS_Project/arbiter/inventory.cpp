// =============================================================================
// inventory.cpp — 20-slot inventory allocator
// =============================================================================
// Implements Section 6 rules:
//
//   1. Pickup tries first-fit placement in primary inventory.
//   2. If no contiguous block of the required size exists, swap out the
//      MINIMUM number of existing weapons to long-term storage to free a
//      contiguous block.
//   3. If long-term storage is also full when it would be needed, the
//      pickup fails gracefully without disturbing existing inventory.
//
// Data model:
//   The inventory is two parallel arrays — inventory_type[20] and
//   inventory_instance[20]. Two adjacent cells belong to the same weapon
//   iff BOTH type AND instance match. This lets us put two Splinter Sticks
//   side by side (at e.g. slots 10-11 and 12-13) and still treat them as
//   distinct weapons. A monotonic next_instance_id counter assigns fresh
//   instance IDs at pickup time.
//
// Algorithm for the "minimum eviction" step:
//   For each candidate placement position p in [0, 20 - slot_size]:
//     count the number of distinct weapon INSTANCES whose cells overlap
//     [p, p+size).
//   Pick the position with the smallest count. Tie-break on smallest
//   total slot footprint of evictees (so we'd rather evict a 2-slot
//   Splinter Stick than a 10-slot Solar Core when both options would
//   work).
// =============================================================================

#include "inventory.h"
#include <string.h>
#include <stdio.h>

// -----------------------------------------------------------------------------
// Internal helpers
// -----------------------------------------------------------------------------

// Find the first free contiguous block of exactly `size` slots.
// Returns the start index, or -1 if none exists.
static int find_first_fit(const Entity& e, int size)
{
    int run = 0;
    for (int i = 0; i < INVENTORY_SLOTS; ++i) {
        if (e.inventory_type[i] == WEAPON_NONE) {
            run++;
            if (run >= size) return i - size + 1;
        } else {
            run = 0;
        }
    }
    return -1;
}

// Walk one weapon instance starting at slot `s` and return its end (exclusive).
// A weapon instance ends as soon as either the type or the instance changes.
static int walk_instance_end(const Entity& e, int s)
{
    int t   = e.inventory_type[s];
    int ins = e.inventory_instance[s];
    int end = s;
    while (end < INVENTORY_SLOTS &&
           e.inventory_type[end] == t &&
           e.inventory_instance[end] == ins) {
        end++;
    }
    return end;
}

// Walk one weapon instance starting at slot `s` and return its start (inclusive).
static int walk_instance_start(const Entity& e, int s)
{
    int t   = e.inventory_type[s];
    int ins = e.inventory_instance[s];
    int start = s;
    while (start > 0 &&
           e.inventory_type[start - 1] == t &&
           e.inventory_instance[start - 1] == ins) {
        start--;
    }
    return start;
}

// Gather distinct weapon instances whose footprint overlaps [start, end).
// Writes (start_slot, length, weapon_type_id) tuples into the output arrays
// and returns the number written.
//
// Walks the entire inventory once to handle weapons that straddle the window
// boundary correctly.
static int gather_overlapping_weapons(const Entity& e,
                                      int win_start, int len,
                                      int starts[], int lengths[], int ids[],
                                      int cap)
{
    int count = 0;
    int win_end = win_start + len;

    int s = 0;
    while (s < INVENTORY_SLOTS) {
        if (e.inventory_type[s] == WEAPON_NONE) { s++; continue; }

        int instance_end = walk_instance_end(e, s);
        int run_len      = instance_end - s;

        // Does this instance overlap [win_start, win_end)?
        if (s < win_end && instance_end > win_start) {
            if (count < cap) {
                starts[count]  = s;
                lengths[count] = run_len;
                ids[count]     = e.inventory_type[s];
                count++;
            }
        }
        s = instance_end;
    }
    return count;
}

// Place a weapon at known-free slots [start, start+size) using a fresh
// instance id from the entity's counter.
static void place_weapon(Entity& e, int start, int weapon_id)
{
    int size = WEAPON_TABLE[weapon_id].slot_size;
    int instance_id = e.next_instance_id++;
    if (e.next_instance_id < 0) e.next_instance_id = 1;   // wrap, skip 0
    for (int i = start; i < start + size; ++i) {
        e.inventory_type[i]     = weapon_id;
        e.inventory_instance[i] = instance_id;
    }
}

// =============================================================================
// Public API
// =============================================================================

void inventory_init(Entity& e)
{
    for (int i = 0; i < INVENTORY_SLOTS; ++i) {
        e.inventory_type[i]     = WEAPON_NONE;
        e.inventory_instance[i] = 0;
    }
    for (int i = 0; i < LONG_TERM_SLOTS; ++i) e.long_term[i] = WEAPON_NONE;
    e.long_term_count   = 0;
    e.next_instance_id  = 1;   // 0 reserved for "empty cell"
}

bool inventory_remove_at(Entity& e, int slot)
{
    if (slot < 0 || slot >= INVENTORY_SLOTS) return false;
    if (e.inventory_type[slot] == WEAPON_NONE) return false;

    int s = walk_instance_start(e, slot);
    int e_idx = walk_instance_end(e, slot);
    for (int i = s; i < e_idx; ++i) {
        e.inventory_type[i]     = WEAPON_NONE;
        e.inventory_instance[i] = 0;
    }
    return true;
}

bool inventory_add_to_long_term(Entity& e, int weapon_id)
{
    if (e.long_term_count >= LONG_TERM_SLOTS) return false;
    e.long_term[e.long_term_count++] = weapon_id;
    return true;
}

void inventory_remove_from_long_term(Entity& e, int lts_index)
{
    if (lts_index < 0 || lts_index >= e.long_term_count) return;
    // Swap-with-last for O(1) removal.
    e.long_term[lts_index] = e.long_term[e.long_term_count - 1];
    e.long_term[e.long_term_count - 1] = WEAPON_NONE;
    e.long_term_count--;
}

int inventory_weapon_at(const Entity& e, int slot,
                        int* start_slot_out, int* length_out)
{
    if (slot < 0 || slot >= INVENTORY_SLOTS) return WEAPON_NONE;
    if (e.inventory_type[slot] == WEAPON_NONE) return WEAPON_NONE;

    int s     = walk_instance_start(e, slot);
    int e_idx = walk_instance_end(e, slot);
    if (start_slot_out) *start_slot_out = s;
    if (length_out)     *length_out     = e_idx - s;
    return e.inventory_type[slot];
}

InventoryResult inventory_pickup(Entity& e, int weapon_id)
{
    InventoryResult result;
    memset(&result, 0, sizeof(result));
    result.placed_at_slot = -1;

    if (weapon_id < 0 || weapon_id >= MAX_WEAPON_TYPES) {
        return result;   // success = false
    }

    int size = WEAPON_TABLE[weapon_id].slot_size;
    if (size <= 0 || size > INVENTORY_SLOTS) return result;

    // -- Easy path: first-fit free block -------------------------------------
    int slot = find_first_fit(e, size);
    if (slot >= 0) {
        place_weapon(e, slot, weapon_id);
        result.success        = true;
        result.placed_at_slot = slot;
        result.num_evicted    = 0;
        return result;
    }

    // -- Hard path: pick placement position requiring fewest evictions -------
    int best_p             = -1;
    int best_evict_count   = INVENTORY_SLOTS + 1;
    int best_evict_total   = INVENTORY_SLOTS + 1;
    int best_starts[INVENTORY_SLOTS];
    int best_lengths[INVENTORY_SLOTS];
    int best_ids[INVENTORY_SLOTS];
    memset(best_starts,  0, sizeof(best_starts));
    memset(best_lengths, 0, sizeof(best_lengths));
    memset(best_ids,     0, sizeof(best_ids));

    for (int p = 0; p + size <= INVENTORY_SLOTS; ++p) {
        int starts[INVENTORY_SLOTS];
        int lengths[INVENTORY_SLOTS];
        int ids[INVENTORY_SLOTS];
        int n = gather_overlapping_weapons(e, p, size,
                                           starts, lengths, ids,
                                           INVENTORY_SLOTS);

        // Sum total slots that would be freed by evicting these.
        int total = 0;
        for (int k = 0; k < n; ++k) total += lengths[k];

        // Tie-break: fewer distinct evictions wins; on ties, smaller total
        // footprint wins (don't evict a Solar Core when a Splinter Stick
        // would suffice).
        bool better =
            (n < best_evict_count) ||
            (n == best_evict_count && total < best_evict_total);

        if (better) {
            best_p           = p;
            best_evict_count = n;
            best_evict_total = total;
            for (int k = 0; k < n; ++k) {
                best_starts[k]  = starts[k];
                best_lengths[k] = lengths[k];
                best_ids[k]     = ids[k];
            }
        }
    }

    if (best_p < 0 || best_evict_count == 0) {
        // best_evict_count == 0 here would imply find_first_fit missed a free
        // block, which it shouldn't. Defensive guard.
        return result;
    }

    // Verify long-term storage has room for all evictees BEFORE we mutate.
    if (e.long_term_count + best_evict_count > LONG_TERM_SLOTS) {
        return result;   // success = false, primary inventory untouched
    }

    // Perform the evictions.
    for (int k = 0; k < best_evict_count; ++k) {
        inventory_add_to_long_term(e, best_ids[k]);
        for (int i = best_starts[k]; i < best_starts[k] + best_lengths[k]; ++i) {
            e.inventory_type[i]     = WEAPON_NONE;
            e.inventory_instance[i] = 0;
        }
        if (k < (int)(sizeof(result.evicted_ids) / sizeof(result.evicted_ids[0]))) {
            result.evicted_ids[k] = best_ids[k];
        }
    }

    // Place the new weapon in the now-clear window.
    place_weapon(e, best_p, weapon_id);

    result.success        = true;
    result.placed_at_slot = best_p;
    result.num_evicted    = best_evict_count;
    return result;
}

InventoryResult inventory_swap_in(Entity& e, int lts_index)
{
    InventoryResult result;
    memset(&result, 0, sizeof(result));
    result.placed_at_slot = -1;

    if (lts_index < 0 || lts_index >= e.long_term_count) return result;

    int weapon_id = e.long_term[lts_index];
    if (weapon_id < 0 || weapon_id >= MAX_WEAPON_TYPES) return result;

    // Remove from long-term first; restore on failure.
    inventory_remove_from_long_term(e, lts_index);
    InventoryResult r = inventory_pickup(e, weapon_id);
    if (!r.success) {
        inventory_add_to_long_term(e, weapon_id);
    }
    return r;
}
