// =============================================================================
// ui_renderer.h — SFML UI for HIP (window, rendering, event queue)
// =============================================================================
// One thread (the main thread of HIP) owns the SFML window. It runs both
// the event polling loop and the rendering at ~60 FPS. Captured input
// events are pushed to a thread-safe queue; player threads (one per
// player character, spawned in hip.cpp) pop from the queue when it's
// their turn to act.
//
// Why one thread does both polling and drawing: SFML 2.x sf::RenderWindow
// is NOT thread-safe. The thread that created the window must do all
// event polling and all draw calls on it.
//
// Layout:
//   * Top status bar: roll seed, status, kills, active entity
//   * Players row: HP bar, stamina bar, name, status flags
//   * Enemies row: same card style — clickable for target selection
//   * Right column: artifact panel + dropped weapon notice
//   * Bottom: action menu (when player active) + scrolling action log
//
// Dependencies: SFML (graphics + window + system), shared.h.
// =============================================================================

#ifndef CHRONO_RIFT_UI_RENDERER_H
#define CHRONO_RIFT_UI_RENDERER_H

#include "shared.h"
#include <pthread.h>
#include <semaphore.h>

// -----------------------------------------------------------------------------
// UIEvent — the thread-safe event queue payload
// -----------------------------------------------------------------------------

enum UIEventType {
    UI_EVT_NONE          = 0,
    UI_EVT_KEY           = 1,    // key_code holds the SFML key (or our remap)
    UI_EVT_MOUSE_CLICK   = 2,    // mouse_x / mouse_y hold the click position
    UI_EVT_WINDOW_CLOSED = 3     // window close requested (e.g., user clicked X)
};

struct UIEvent {
    UIEventType type;
    int  key_code;       // remapped to ASCII or our own codes (see UI_KEY_*)
    int  mouse_x;
    int  mouse_y;
    int  clicked_entity; // -1 if click did not hit any entity card; else entity id
};

// Logical key codes we use for menu input. We map SFML keys to these so
// player threads don't need to depend on SFML.
#define UI_KEY_1   '1'
#define UI_KEY_2   '2'
#define UI_KEY_3   '3'
#define UI_KEY_4   '4'
#define UI_KEY_5   '5'
#define UI_KEY_6   '6'
#define UI_KEY_7   '7'
#define UI_KEY_8   '8'
#define UI_KEY_9   '9'
#define UI_KEY_0   '0'
#define UI_KEY_Q   'Q'
#define UI_KEY_S   'S'
#define UI_KEY_L   'L'
#define UI_KEY_E   'E'
#define UI_KEY_ESC 27

// -----------------------------------------------------------------------------
// Event queue
// -----------------------------------------------------------------------------
//
// Bounded ring buffer guarded by a mutex + counting semaphore. The renderer
// thread pushes; player threads (one at a time — only the active player)
// pop.
//
// The queue is a HIP-internal data structure — it lives in HIP-local memory,
// never in shared memory.

#define UI_EVT_QUEUE_CAP 256

struct EventQueue {
    UIEvent buf[UI_EVT_QUEUE_CAP];
    int head, tail, count;
    pthread_mutex_t mutex;
    sem_t           items;   // posted on push; sem_wait/timedwait on pop
};

void evtq_init(EventQueue* q);
void evtq_destroy(EventQueue* q);

// Push an event. Returns false if the queue is full (rare — capacity 256).
// Called by the renderer thread.
bool evtq_push(EventQueue* q, const UIEvent& e);

// Pop next event with a timeout. Returns false on timeout.
// Called by the active player thread.
bool evtq_pop_timeout(EventQueue* q, UIEvent* out, int timeout_ms);

// Drain any stale events. Called by player threads at start of turn.
void evtq_drain(EventQueue* q);

// -----------------------------------------------------------------------------
// UI lifecycle
// -----------------------------------------------------------------------------

// UIContext lives in HIP-local memory. Owned by hip.cpp's main function.
struct UIContext;

// Create the window and load the font. Must be called from HIP's main thread.
// Returns NULL if the window or font can't be initialized.
UIContext* ui_init(GameState* gs, EventQueue* evtq);

// Run the main UI loop until ui_request_close() is called or the game ends.
// MUST be called from the same thread that called ui_init() (SFML rule).
// Polls events at ~120 Hz and redraws at ~60 Hz.
void ui_run_main_loop(UIContext* ctx);

// Ask the main loop to exit (called from another thread on shutdown).
// Async-signal-safe-ish: just flips a volatile flag.
void ui_request_close(UIContext* ctx);

// Free SFML resources. Call from the same thread that called ui_init.
void ui_shutdown(UIContext* ctx);

#endif // CHRONO_RIFT_UI_RENDERER_H
