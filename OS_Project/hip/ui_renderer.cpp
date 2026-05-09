// =============================================================================
// ui_renderer.cpp — SFML UI implementation
// =============================================================================
// Single-thread renderer + event poller. Lives in HIP's main thread.
// =============================================================================

#include "ui_renderer.h"

#include <SFML/Graphics.hpp>
#include <SFML/Window.hpp>
#include <SFML/System.hpp>

#include <pthread.h>
#include <semaphore.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

// =============================================================================
// Robust mutex lock with EOWNERDEAD recovery
// =============================================================================

static int robust_lock(pthread_mutex_t* m)
{
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD) { pthread_mutex_consistent(m); return 0; }
    return rc;
}

// =============================================================================
// Event queue implementation
// =============================================================================

void evtq_init(EventQueue* q)
{
    memset(q, 0, sizeof(*q));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutex_init(&q->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    sem_init(&q->items, 0, 0);
}

void evtq_destroy(EventQueue* q)
{
    pthread_mutex_destroy(&q->mutex);
    sem_destroy(&q->items);
}

bool evtq_push(EventQueue* q, const UIEvent& e)
{
    pthread_mutex_lock(&q->mutex);
    if (q->count >= UI_EVT_QUEUE_CAP) {
        pthread_mutex_unlock(&q->mutex);
        return false;
    }
    q->buf[q->tail] = e;
    q->tail = (q->tail + 1) % UI_EVT_QUEUE_CAP;
    q->count++;
    pthread_mutex_unlock(&q->mutex);
    sem_post(&q->items);
    return true;
}

bool evtq_pop_timeout(EventQueue* q, UIEvent* out, int timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += timeout_ms / 1000;
    ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }

    int rc;
    do { rc = sem_timedwait(&q->items, &ts); } while (rc == -1 && errno == EINTR);
    if (rc != 0) return false;

    pthread_mutex_lock(&q->mutex);
    if (q->count == 0) { pthread_mutex_unlock(&q->mutex); return false; }
    *out = q->buf[q->head];
    q->head = (q->head + 1) % UI_EVT_QUEUE_CAP;
    q->count--;
    pthread_mutex_unlock(&q->mutex);
    return true;
}

void evtq_drain(EventQueue* q)
{
    pthread_mutex_lock(&q->mutex);
    while (q->count > 0) {
        q->head = (q->head + 1) % UI_EVT_QUEUE_CAP;
        q->count--;
        // also drain a token from the semaphore
        sem_trywait(&q->items);
    }
    pthread_mutex_unlock(&q->mutex);
}

// =============================================================================
// Visual constants — colors, sizes, positions
// =============================================================================

static const sf::Color CLR_BG          (16, 18, 26);     // dark navy
static const sf::Color CLR_PANEL_BG    (28, 32, 44);
static const sf::Color CLR_PANEL_OUTLN (60, 68, 88);
static const sf::Color CLR_TEXT        (220, 224, 230);
static const sf::Color CLR_TEXT_DIM    (140, 148, 162);
static const sf::Color CLR_HEADER      (255, 222, 110);  // warm gold
static const sf::Color CLR_PLAYER      (96, 180, 255);   // cool blue
static const sf::Color CLR_ENEMY       (235, 96, 96);    // warm red
static const sf::Color CLR_HP_BAR      (118, 220, 110);  // green
static const sf::Color CLR_HP_BAR_LOW  (235, 96, 96);
static const sf::Color CLR_STA_BAR     (255, 200, 80);   // amber
static const sf::Color CLR_BAR_BG      (50, 56, 72);
static const sf::Color CLR_ACTIVE_RING (255, 222, 110);  // matches header
static const sf::Color CLR_STUNNED     (190, 120, 220);  // purple
static const sf::Color CLR_LOG_BG      (12, 14, 20);

#define WIN_W   1200
#define WIN_H   880
#define MARGIN  16
#define CARD_W  220
#define CARD_H  92
#define BAR_H   12

// Font fallback paths — try these in order.
static const char* FONT_PATHS[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/System/Library/Fonts/Helvetica.ttc",
    "/Library/Fonts/Arial.ttf",
    NULL
};

// =============================================================================
// UIContext — owned by hip.cpp's main thread
// =============================================================================

struct EntityHitbox {
    int entity_id;
    sf::IntRect rect;
};

struct UIContext {
    GameState*     gs;
    EventQueue*    evtq;

    sf::RenderWindow*  window;
    sf::Font*          font;
    bool               font_loaded;

    // Hitboxes recorded each frame so mouse clicks can be mapped to entities.
    EntityHitbox       hitboxes[MAX_ENTITIES];
    int                hitbox_count;

    // Snapshot taken under the lock; rendered without holding any lock.
    struct Snapshot {
        GameStatus status;
        int  active_entity_id;
        int  num_players;
        int  num_enemies;
        int  enemies_killed;
        uint64_t roll_seed;
        Entity entities[MAX_ENTITIES];
        ArtifactRecord artifacts[ART_COUNT];
        bool weapon_dropped;
        int  dropped_weapon_id;
        int  log_count;
        char log_lines[ACTION_LOG_LINES][ACTION_LOG_LINE_LEN];
    } snap;

    volatile bool close_requested;
};

// =============================================================================
// Snapshot helper — copy state under brief locks, render without locks
// =============================================================================

static void take_snapshot(UIContext* ctx)
{
    GameState* gs = ctx->gs;
    UIContext::Snapshot& s = ctx->snap;
    memset(&s, 0, sizeof(s));

    if (robust_lock(&gs->state_mutex) == 0) {
        s.status            = gs->status;
        s.active_entity_id  = gs->active_entity_id;
        s.num_players       = gs->num_players;
        s.num_enemies       = gs->num_enemies;
        s.enemies_killed    = gs->enemies_killed;
        s.roll_seed         = gs->roll_seed;
        s.weapon_dropped    = gs->weapon_dropped;
        s.dropped_weapon_id = gs->dropped_weapon_id;
        memcpy(s.entities, gs->entities, sizeof(gs->entities));
        pthread_mutex_unlock(&gs->state_mutex);
    }

    if (robust_lock(&gs->artifact_mutex) == 0) {
        memcpy(s.artifacts, gs->artifacts, sizeof(gs->artifacts));
        pthread_mutex_unlock(&gs->artifact_mutex);
    }

    if (robust_lock(&gs->log_mutex) == 0) {
        int head = gs->log_head, count = gs->log_count;
        s.log_count = count;
        int start = (head - count + ACTION_LOG_LINES) % ACTION_LOG_LINES;
        for (int i = 0; i < count; ++i) {
            int idx = (start + i) % ACTION_LOG_LINES;
            strncpy(s.log_lines[i], gs->log[idx].text, ACTION_LOG_LINE_LEN - 1);
            s.log_lines[i][ACTION_LOG_LINE_LEN - 1] = '\0';
        }
        pthread_mutex_unlock(&gs->log_mutex);
    }
}

// =============================================================================
// Drawing primitives
// =============================================================================

static void draw_rect(sf::RenderWindow& w, int x, int y, int width, int height,
                      sf::Color fill,
                      sf::Color outline = sf::Color::Transparent,
                      float outline_thickness = 0.f)
{
    sf::RectangleShape r(sf::Vector2f((float)width, (float)height));
    r.setPosition((float)x, (float)y);
    r.setFillColor(fill);
    if (outline_thickness > 0.f) {
        r.setOutlineColor(outline);
        r.setOutlineThickness(outline_thickness);
    }
    w.draw(r);
}

static void draw_text(sf::RenderWindow& w, const sf::Font& f,
                      const char* str, int x, int y, int size,
                      sf::Color color, bool bold = false)
{
    sf::Text t;
    t.setFont(f);
    t.setString(str);
    t.setCharacterSize((unsigned)size);
    t.setFillColor(color);
    if (bold) t.setStyle(sf::Text::Bold);
    t.setPosition((float)x, (float)y);
    w.draw(t);
}

// Draw a labeled horizontal bar.
static void draw_bar(sf::RenderWindow& w, int x, int y, int width, int height,
                     int cur, int max, sf::Color fill, sf::Color bg)
{
    if (max <= 0) max = 1;
    if (cur < 0) cur = 0;
    if (cur > max) cur = max;
    draw_rect(w, x, y, width, height, bg);
    // Use 64-bit arithmetic — player HP can be huge (roll seed + rand(100..1000),
    // where roll seed could be 24 million+). cur * width must not overflow int32.
    long long filled = ((long long)cur * (long long)width) / (long long)max;
    if (filled > 0) {
        draw_rect(w, x, y, (int)filled, height, fill);
    }
}

// Decide HP bar color based on percentage.
static sf::Color hp_color(int cur, int max)
{
    if (max <= 0) return CLR_HP_BAR;
    long long pct = ((long long)cur * 100LL) / (long long)max;
    if (pct < 30) return CLR_HP_BAR_LOW;
    if (pct < 60) return sf::Color(220, 200, 90); // yellow
    return CLR_HP_BAR;
}

// =============================================================================
// Card rendering: one per entity
// =============================================================================

static void draw_entity_card(UIContext* ctx, const Entity& e, int x, int y,
                             bool is_active)
{
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;

    // Outer frame.
    sf::Color outline = is_active ? CLR_ACTIVE_RING : CLR_PANEL_OUTLN;
    float thickness   = is_active ? 3.f : 1.f;
    draw_rect(w, x, y, CARD_W, CARD_H, CLR_PANEL_BG, outline, thickness);

    // Title bar with name + entity id.
    sf::Color title_color = (e.kind == KIND_PLAYER) ? CLR_PLAYER : CLR_ENEMY;
    draw_rect(w, x, y, CARD_W, 22, sf::Color(title_color.r, title_color.g, title_color.b, 60));

    char title[64];
    snprintf(title, sizeof(title), "%s #%d",
             (e.kind == KIND_PLAYER) ? "Player" : "Enemy", e.id);
    draw_text(w, f, title, x + 8, y + 3, 14, title_color, true);

    // Status label on the right side of the title.
    if (e.stunned) {
        draw_text(w, f, "STUNNED", x + CARD_W - 70, y + 4, 12, CLR_STUNNED, true);
    }

    // HP bar with numeric label.
    char hp_str[32];
    snprintf(hp_str, sizeof(hp_str), "HP %d/%d", e.hp, e.max_hp);
    draw_text(w, f, hp_str, x + 8, y + 26, 12, CLR_TEXT);
    draw_bar(w, x + 8, y + 42, CARD_W - 16, BAR_H,
             e.hp, e.max_hp, hp_color(e.hp, e.max_hp), CLR_BAR_BG);

    // Stamina bar with numeric label.
    char sta_str[32];
    snprintf(sta_str, sizeof(sta_str), "STA %d/%d", e.stamina, e.max_stamina);
    draw_text(w, f, sta_str, x + 8, y + 56, 12, CLR_TEXT);
    draw_bar(w, x + 8, y + 72, CARD_W - 16, BAR_H,
             e.stamina, e.max_stamina, CLR_STA_BAR, CLR_BAR_BG);

    // Record hitbox so mouse clicks can identify this entity.
    if (ctx->hitbox_count < MAX_ENTITIES) {
        ctx->hitboxes[ctx->hitbox_count].entity_id = e.id;
        ctx->hitboxes[ctx->hitbox_count].rect = sf::IntRect(x, y, CARD_W, CARD_H);
        ctx->hitbox_count++;
    }
}

// =============================================================================
// Frame composition
// =============================================================================

static void draw_top_bar(UIContext* ctx)
{
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;
    const auto& s       = ctx->snap;

    draw_rect(w, 0, 0, WIN_W, 48, CLR_PANEL_BG);
    draw_text(w, f, "CHRONO RIFT", MARGIN, 8, 24, CLR_HEADER, true);

    char info[128];
    const char* status_str =
        s.status == GAME_RUNNING ? "RUNNING" :
        s.status == GAME_WON     ? "WON!" :
        s.status == GAME_LOST    ? "LOST"   : "QUIT";
    snprintf(info, sizeof(info),
             "Roll: %llu    Status: %s    Kills: %d/%d    Active: e%d",
             (unsigned long long)s.roll_seed, status_str,
             s.enemies_killed, WIN_KILL_COUNT, s.active_entity_id);
    draw_text(w, f, info, 280, 14, 14, CLR_TEXT);
}

static void draw_player_row(UIContext* ctx)
{
    const auto& s = ctx->snap;
    int y = 60;
    draw_text(*ctx->window, *ctx->font, "Players", MARGIN, y, 16, CLR_HEADER, true);
    y += 24;

    int x = MARGIN;
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        const Entity& e = s.entities[i];
        if (e.kind != KIND_PLAYER || !e.alive) continue;
        bool active = (s.active_entity_id == e.id);
        draw_entity_card(ctx, e, x, y, active);
        x += CARD_W + 12;
        if (x + CARD_W > WIN_W - 280) break;   // wrap if needed
    }
}

static void draw_enemy_grid(UIContext* ctx)
{
    const auto& s = ctx->snap;
    int y = 200;
    draw_text(*ctx->window, *ctx->font, "Enemies", MARGIN, y, 16, CLR_HEADER, true);
    y += 24;

    int x = MARGIN;
    int row_y = y;
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        const Entity& e = s.entities[i];
        if (e.kind != KIND_ENEMY || !e.alive) continue;
        bool active = (s.active_entity_id == e.id);
        draw_entity_card(ctx, e, x, row_y, active);
        x += CARD_W + 12;
        if (x + CARD_W > WIN_W - 280) {
            x = MARGIN;
            row_y += CARD_H + 12;
        }
    }
}

static void draw_artifact_panel(UIContext* ctx)
{
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;
    const auto& s       = ctx->snap;

    int panel_x = WIN_W - 260;
    int panel_y = 60;
    int panel_w = 244;
    int panel_h = 200;
    draw_rect(w, panel_x, panel_y, panel_w, panel_h,
              CLR_PANEL_BG, CLR_PANEL_OUTLN, 1.f);
    draw_text(w, f, "Artifacts", panel_x + 12, panel_y + 8, 16, CLR_HEADER, true);

    int yy = panel_y + 36;
    for (int i = 0; i < ART_COUNT; ++i) {
        const ArtifactRecord& a = s.artifacts[i];
        char line[96];
        const char* state_str =
            a.state == ARTIFACT_ABSENT ? "absent" :
            a.state == ARTIFACT_FREE   ? "free"   : "held";
        if (a.state == ARTIFACT_HELD) {
            snprintf(line, sizeof(line), "%s: held by e%d",
                     artifact_name(i), a.holder_id);
        } else {
            snprintf(line, sizeof(line), "%s: %s", artifact_name(i), state_str);
        }
        sf::Color c = (a.state == ARTIFACT_HELD) ? CLR_TEXT : CLR_TEXT_DIM;
        if (a.state == ARTIFACT_FREE) c = CLR_HEADER;
        draw_text(w, f, line, panel_x + 12, yy, 13, c);
        yy += 22;
    }

    // Dropped weapon notice.
    yy += 12;
    if (s.weapon_dropped) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s on the ground!",
                 weapon_name(s.dropped_weapon_id));
        draw_text(w, f, "DROP:", panel_x + 12, yy, 13, CLR_HEADER, true);
        draw_text(w, f, buf,     panel_x + 60, yy, 13, CLR_TEXT);
    }
}

static void draw_action_log(UIContext* ctx)
{
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;
    const auto& s       = ctx->snap;

    int log_x = MARGIN;
    int log_y = 580;
    int log_w = WIN_W - 2 * MARGIN;
    int log_h = 270;
    draw_rect(w, log_x, log_y, log_w, log_h, CLR_LOG_BG, CLR_PANEL_OUTLN, 1.f);
    draw_text(w, f, "Action Log", log_x + 12, log_y + 8, 16, CLR_HEADER, true);

    // Show last 15 lines.
    int max_lines = 15;
    int n = s.log_count;
    int start = (n > max_lines) ? (n - max_lines) : 0;
    int yy = log_y + 36;
    for (int i = start; i < n; ++i) {
        draw_text(w, f, s.log_lines[i], log_x + 12, yy, 13, CLR_TEXT);
        yy += 16;
        if (yy > log_y + log_h - 8) break;
    }
}

static void draw_action_menu(UIContext* ctx)
{
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;
    const auto& s       = ctx->snap;

    // Only show when an alive player is the active entity.
    int aid = s.active_entity_id;
    if (aid < 0 || aid >= MAX_ENTITIES) return;
    if (s.entities[aid].kind != KIND_PLAYER) return;
    if (!s.entities[aid].alive) return;

    int menu_x = WIN_W - 260;
    int menu_y = 280;
    int menu_w = 244;
    int menu_h = 220;
    draw_rect(w, menu_x, menu_y, menu_w, menu_h,
              CLR_PANEL_BG, CLR_ACTIVE_RING, 2.f);
    char header[64];
    snprintf(header, sizeof(header), "Player %d's turn", aid);
    draw_text(w, f, header, menu_x + 12, menu_y + 8, 16, CLR_HEADER, true);

    static const char* MENU[] = {
        "[1] Strike",
        "[2] Exhaust",
        "[3] Use Weapon",
        "[4] Swap In",
        "[5] Heal",
        "[6] Skip",
        "[7] Ultimate",
        "[8] Pickup",
        "[Q] Quit",
        NULL
    };
    int yy = menu_y + 34;
    for (int i = 0; MENU[i]; ++i) {
        draw_text(w, f, MENU[i], menu_x + 12, yy, 14, CLR_TEXT);
        yy += 18;
    }
}

static void draw_endgame_overlay(UIContext* ctx)
{
    if (ctx->snap.status == GAME_RUNNING) return;
    sf::RenderWindow& w = *ctx->window;
    const sf::Font& f   = *ctx->font;
    // Dim the screen.
    draw_rect(w, 0, 0, WIN_W, WIN_H, sf::Color(0, 0, 0, 180));
    const char* txt =
        ctx->snap.status == GAME_WON  ? "VICTORY" :
        ctx->snap.status == GAME_LOST ? "DEFEAT"  :
        ctx->snap.status == GAME_QUIT ? "QUIT"    : "GAME OVER";
    sf::Color c =
        ctx->snap.status == GAME_WON  ? sf::Color(120, 240, 120) :
        ctx->snap.status == GAME_LOST ? sf::Color(240, 120, 120) :
                                        sf::Color(240, 240, 240);
    sf::Text t;
    t.setFont(f);
    t.setString(txt);
    t.setCharacterSize(72);
    t.setFillColor(c);
    t.setStyle(sf::Text::Bold);
    sf::FloatRect bounds = t.getLocalBounds();
    t.setPosition((WIN_W - bounds.width) / 2.f, (WIN_H - bounds.height) / 2.f - 40.f);
    w.draw(t);

    char sub[128];
    snprintf(sub, sizeof(sub), "Kills: %d/%d. Window will close shortly.",
             ctx->snap.enemies_killed, WIN_KILL_COUNT);
    sf::Text st;
    st.setFont(f); st.setString(sub); st.setCharacterSize(20);
    st.setFillColor(CLR_TEXT);
    sf::FloatRect sb = st.getLocalBounds();
    st.setPosition((WIN_W - sb.width) / 2.f, (WIN_H - sb.height) / 2.f + 40.f);
    w.draw(st);
}

static void draw_full_frame(UIContext* ctx)
{
    sf::RenderWindow& w = *ctx->window;
    w.clear(CLR_BG);

    ctx->hitbox_count = 0;   // reset hitboxes for this frame

    draw_top_bar(ctx);
    draw_player_row(ctx);
    draw_enemy_grid(ctx);
    draw_artifact_panel(ctx);
    draw_action_menu(ctx);
    draw_action_log(ctx);
    draw_endgame_overlay(ctx);

    w.display();
}

// =============================================================================
// Event translation: SFML events → UIEvent
// =============================================================================

static int sfml_to_keycode(sf::Keyboard::Key k)
{
    switch (k) {
        case sf::Keyboard::Num0: case sf::Keyboard::Numpad0: return UI_KEY_0;
        case sf::Keyboard::Num1: case sf::Keyboard::Numpad1: return UI_KEY_1;
        case sf::Keyboard::Num2: case sf::Keyboard::Numpad2: return UI_KEY_2;
        case sf::Keyboard::Num3: case sf::Keyboard::Numpad3: return UI_KEY_3;
        case sf::Keyboard::Num4: case sf::Keyboard::Numpad4: return UI_KEY_4;
        case sf::Keyboard::Num5: case sf::Keyboard::Numpad5: return UI_KEY_5;
        case sf::Keyboard::Num6: case sf::Keyboard::Numpad6: return UI_KEY_6;
        case sf::Keyboard::Num7: case sf::Keyboard::Numpad7: return UI_KEY_7;
        case sf::Keyboard::Num8: case sf::Keyboard::Numpad8: return UI_KEY_8;
        case sf::Keyboard::Num9: case sf::Keyboard::Numpad9: return UI_KEY_9;
        case sf::Keyboard::Q:      return UI_KEY_Q;
        case sf::Keyboard::S:      return UI_KEY_S;
        case sf::Keyboard::L:      return UI_KEY_L;
        case sf::Keyboard::E:      return UI_KEY_E;
        case sf::Keyboard::Escape: return UI_KEY_ESC;
        // Map letters a-j to "slot 10-19" for inventory selection.
        case sf::Keyboard::A: return 'a';
        case sf::Keyboard::B: return 'b';
        case sf::Keyboard::C: return 'c';
        case sf::Keyboard::D: return 'd';
        case sf::Keyboard::F: return 'f';
        case sf::Keyboard::G: return 'g';
        case sf::Keyboard::H: return 'h';
        case sf::Keyboard::I: return 'i';
        case sf::Keyboard::J: return 'j';
        default: return -1;
    }
}

// Find which entity (if any) is at the given pixel coordinates. Uses the
// hitboxes recorded in the most recent frame.
static int hit_entity_at(UIContext* ctx, int mx, int my)
{
    for (int i = 0; i < ctx->hitbox_count; ++i) {
        if (ctx->hitboxes[i].rect.contains(mx, my)) {
            return ctx->hitboxes[i].entity_id;
        }
    }
    return -1;
}

// Pump SFML events; convert relevant ones into UIEvents on our queue.
static void pump_events(UIContext* ctx)
{
    sf::Event ev;
    while (ctx->window->pollEvent(ev)) {
        UIEvent out;
        memset(&out, 0, sizeof(out));
        out.clicked_entity = -1;

        if (ev.type == sf::Event::Closed) {
            out.type = UI_EVT_WINDOW_CLOSED;
            evtq_push(ctx->evtq, out);
            ctx->close_requested = true;
            continue;
        }
        if (ev.type == sf::Event::KeyPressed) {
            int code = sfml_to_keycode(ev.key.code);
            if (code >= 0) {
                out.type     = UI_EVT_KEY;
                out.key_code = code;
                evtq_push(ctx->evtq, out);
            }
            continue;
        }
        if (ev.type == sf::Event::MouseButtonPressed &&
            ev.mouseButton.button == sf::Mouse::Left) {
            out.type    = UI_EVT_MOUSE_CLICK;
            out.mouse_x = ev.mouseButton.x;
            out.mouse_y = ev.mouseButton.y;
            out.clicked_entity = hit_entity_at(ctx, out.mouse_x, out.mouse_y);
            evtq_push(ctx->evtq, out);
            continue;
        }
    }
}

// =============================================================================
// Public lifecycle
// =============================================================================

UIContext* ui_init(GameState* gs, EventQueue* evtq)
{
    UIContext* ctx = (UIContext*)calloc(1, sizeof(UIContext));
    if (!ctx) return NULL;

    ctx->gs   = gs;
    ctx->evtq = evtq;

    ctx->window = new sf::RenderWindow(
        sf::VideoMode(WIN_W, WIN_H), "Chrono Rift",
        sf::Style::Titlebar | sf::Style::Close);
    if (!ctx->window || !ctx->window->isOpen()) {
        delete ctx->window;
        free(ctx);
        return NULL;
    }
    ctx->window->setFramerateLimit(60);
    ctx->window->setKeyRepeatEnabled(false);

    ctx->font = new sf::Font();
    ctx->font_loaded = false;
    for (int i = 0; FONT_PATHS[i] != NULL; ++i) {
        if (ctx->font->loadFromFile(FONT_PATHS[i])) {
            ctx->font_loaded = true;
            break;
        }
    }
    if (!ctx->font_loaded) {
        fprintf(stderr,
            "[ui] WARNING: could not load any system font (DejaVu/Helvetica). "
            "Text rendering may be missing. Try: apt-get install fonts-dejavu-core\n");
    }

    ctx->close_requested = false;
    return ctx;
}

void ui_run_main_loop(UIContext* ctx)
{
    if (!ctx || !ctx->window || !ctx->font_loaded) return;

    sf::Clock clock;
    while (ctx->window->isOpen()) {
        if (ctx->close_requested) break;
        if (ctx->gs->status != GAME_RUNNING) {
            // Render the final frame, hold for ~2 seconds, then exit.
            take_snapshot(ctx);
            draw_full_frame(ctx);
            sf::sleep(sf::seconds(2.f));
            break;
        }

        pump_events(ctx);
        take_snapshot(ctx);
        draw_full_frame(ctx);

        // setFramerateLimit handles sleep automatically; nothing to do here.
        (void)clock;
    }
}

void ui_request_close(UIContext* ctx)
{
    if (!ctx) return;
    ctx->close_requested = true;
}

void ui_shutdown(UIContext* ctx)
{
    if (!ctx) return;
    if (ctx->window) {
        if (ctx->window->isOpen()) ctx->window->close();
        delete ctx->window;
    }
    delete ctx->font;
    free(ctx);
}
