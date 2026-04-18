/**
 * XKCD Reader — interactive watchapp
 *
 * Buttons:
 *   UP     — scroll the current comic up (hold to keep scrolling)
 *   DOWN   — scroll the current comic down (hold to keep scrolling)
 *   SELECT — load a random comic
 *   SELECT (long) — toggle alt-text overlay
 *   BACK   — exit
 *   Shake  — also toggles the alt-text overlay
 *
 * The comic pipeline (1-bit dithered bitmap streamed from pkjs in 512-byte
 * chunks) is identical to the watchface. Auto-scroll runs on load but any
 * UP/DOWN press pauses it for the rest of that comic.
 */

#include <pebble.h>

// Platform-dependent bitmap ceiling. Aplite has only 24KB app heap, so keep
// its max bitmap small; larger-memory platforms can hold a 2x-viewport comic
// for higher density when scrolling.
#if defined(PBL_PLATFORM_APLITE) || defined(PBL_PLATFORM_DIORITE)
#  define MAX_IMG_W 200
#  define MAX_IMG_H 260
#elif defined(PBL_PLATFORM_EMERY) || defined(PBL_PLATFORM_GABBRO)
#  define MAX_IMG_W 400
#  define MAX_IMG_H 520
#else   // basalt, chalk, flint — 144/180 wide, 64KB heap
#  define MAX_IMG_W 288
#  define MAX_IMG_H 360
#endif

// Stride padded to 4-byte boundary (Pebble 1-bit GBitmap layout).
#define MAX_BPR      ((MAX_IMG_W + 31) / 32 * 4)
// 512-byte chunks * MAX_CHUNKS must cover MAX_BPR * MAX_IMG_H.
#define CHUNK_SIZE   512
#define MAX_CHUNKS   ((MAX_BPR * MAX_IMG_H + CHUNK_SIZE - 1) / CHUNK_SIZE + 4)

#define TITLE_BUF_LEN 64
#define ALT_BUF_LEN 256
#define STATUS_BUF_LEN 32
#define CAPTION_BUF_LEN 80

#define MSG_TYPE_META  1
#define MSG_TYPE_CHUNK 2

#define CAPTION_STRIP_H 20         // fixed caption height; comic fills the rest

#define AUTOSCROLL_INTERVAL_MS 200
#define AUTOSCROLL_STEP_PX 2
#define AUTOSCROLL_PAUSE_TICKS 12
#define MANUAL_INTERVAL_MS 20      // 50 fps while button held
#define MANUAL_STEP_PX 3           // 150 px/s — smooth but responsive

#define ALT_OVERLAY_MS 6000

typedef enum { SCROLL_NONE = 0, SCROLL_X, SCROLL_Y } ScrollAxis;

static Window *s_main_window;
static Layer *s_comic_layer;
static Layer *s_caption_layer;
static Layer *s_alt_layer;
static AppTimer *s_alt_timer = NULL;
static AppTimer *s_scroll_timer = NULL;
static AppTimer *s_manual_timer = NULL;
static int s_manual_delta = 0;       // sign per manual tick: -1, 0, +1

static GBitmap *s_comic_bitmap = NULL;
static int s_img_w = 0, s_img_h = 0, s_img_bpr = 0;
static int s_chunk_total = 0, s_chunks_received = 0;
static uint8_t s_chunk_mask[MAX_CHUNKS / 8];

static char s_title_buf[TITLE_BUF_LEN] = "";
static char s_alt_buf[ALT_BUF_LEN] = "";
static char s_caption_buf[CAPTION_BUF_LEN] = "";
static char s_status_buf[STATUS_BUF_LEN] = "Loading XKCD...";
static int s_comic_num = 0;
static bool s_image_ready = false;

static int s_scroll_pos = 0, s_scroll_dir = 1, s_scroll_pause = 0;
static ScrollAxis s_scroll_axis = SCROLL_NONE;
static bool s_auto_scroll = true;

// Live viewport size — set from the comic layer bounds at runtime so the
// same code works across 144/180/200/260-wide displays.
static int s_viewport_w = 0;
static int s_viewport_h = 0;

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void comic_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);
    graphics_context_set_fill_color(ctx, GColorWhite);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    if (s_image_ready && s_comic_bitmap) {
        GSize img = gbitmap_get_bounds(s_comic_bitmap).size;
        int x, y;
        if (s_scroll_axis == SCROLL_X) {
            x = -s_scroll_pos;
            y = (bounds.size.h - img.h) / 2;
        } else if (s_scroll_axis == SCROLL_Y) {
            x = (bounds.size.w - img.w) / 2;
            y = -s_scroll_pos;
        } else {
            x = (bounds.size.w - img.w) / 2;
            y = (bounds.size.h - img.h) / 2;
        }
        graphics_context_set_compositing_mode(ctx, GCompOpAssign);
        graphics_draw_bitmap_in_rect(ctx, s_comic_bitmap,
                                     GRect(x, y, img.w, img.h));
    } else {
        graphics_context_set_text_color(ctx, GColorBlack);
        graphics_draw_text(ctx, s_status_buf,
                           fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                           GRect(0, bounds.size.h/2 - 14, bounds.size.w, 28),
                           GTextOverflowModeTrailingEllipsis,
                           GTextAlignmentCenter, NULL);
    }
}

static void caption_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);
    graphics_context_set_fill_color(ctx, GColorBlack);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);
    graphics_context_set_text_color(ctx, GColorWhite);
    GFont font = fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD);

    const char *text = (s_image_ready && s_comic_num > 0)
        ? s_caption_buf
        : s_status_buf;
    // Hint the user about buttons when no comic yet.
    if (text[0] == '\0') text = "UP/DN scroll  SEL random";

    graphics_draw_text(ctx, text, font,
                       GRect(4, 3, bounds.size.w - 8, bounds.size.h),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);
}

static void alt_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);
    graphics_context_set_fill_color(ctx, GColorBlack);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    graphics_context_set_text_color(ctx, GColorWhite);
    GFont tf = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
    GFont bf = fonts_get_system_font(FONT_KEY_GOTHIC_18);

    graphics_draw_text(ctx, s_caption_buf, tf,
                       GRect(6, 4, bounds.size.w - 12, 24),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);
    graphics_context_set_stroke_color(ctx, GColorWhite);
    graphics_draw_line(ctx, GPoint(20, 30),
                       GPoint(bounds.size.w - 20, 30));
    graphics_draw_text(ctx, s_alt_buf[0] ? s_alt_buf : "(no alt text)", bf,
                       GRect(6, 34, bounds.size.w - 12, bounds.size.h - 40),
                       GTextOverflowModeWordWrap,
                       GTextAlignmentLeft, NULL);
}

static void refresh_caption(void) {
    if (s_image_ready && s_comic_num > 0) {
        snprintf(s_caption_buf, sizeof(s_caption_buf),
                 "#%d  %s", s_comic_num, s_title_buf);
    } else {
        s_caption_buf[0] = '\0';
    }
    if (s_caption_layer) layer_mark_dirty(s_caption_layer);
}

// ---------------------------------------------------------------------------
// Auto-scroll timer (paused once user presses a direction button)
// ---------------------------------------------------------------------------

static void scroll_tick(void *data);

static void start_autoscroll(void) {
    if (s_scroll_timer || !s_auto_scroll) return;
    if (s_scroll_axis == SCROLL_NONE) return;
    s_scroll_timer = app_timer_register(AUTOSCROLL_INTERVAL_MS, scroll_tick, NULL);
}

static void stop_autoscroll(void) {
    if (s_scroll_timer) {
        app_timer_cancel(s_scroll_timer);
        s_scroll_timer = NULL;
    }
}

static void scroll_tick(void *data) {
    s_scroll_timer = NULL;
    if (!s_image_ready || !s_comic_bitmap || !s_auto_scroll) return;
    if (s_scroll_axis == SCROLL_NONE) return;

    GRect lb = layer_get_bounds(s_comic_layer);
    GSize bmp = gbitmap_get_bounds(s_comic_bitmap).size;
    int max_scroll = (s_scroll_axis == SCROLL_X)
        ? bmp.w - lb.size.w : bmp.h - lb.size.h;
    if (max_scroll <= 0) return;

    if (s_scroll_pause > 0) {
        s_scroll_pause--;
    } else {
        s_scroll_pos += s_scroll_dir * AUTOSCROLL_STEP_PX;
        if (s_scroll_pos >= max_scroll) {
            s_scroll_pos = max_scroll;
            s_scroll_dir = -1;
            s_scroll_pause = AUTOSCROLL_PAUSE_TICKS;
        } else if (s_scroll_pos <= 0) {
            s_scroll_pos = 0;
            s_scroll_dir = 1;
            s_scroll_pause = AUTOSCROLL_PAUSE_TICKS;
        }
        layer_mark_dirty(s_comic_layer);
    }
    s_scroll_timer = app_timer_register(AUTOSCROLL_INTERVAL_MS, scroll_tick, NULL);
}

// ---------------------------------------------------------------------------
// Manual scroll (UP/DOWN buttons)
// ---------------------------------------------------------------------------

static bool advance_scroll_by(int delta) {
    if (!s_image_ready || !s_comic_bitmap) return false;
    GRect lb = layer_get_bounds(s_comic_layer);
    GSize bmp = gbitmap_get_bounds(s_comic_bitmap).size;
    int axis_max;
    if (s_scroll_axis == SCROLL_X) {
        axis_max = bmp.w - lb.size.w;
    } else if (s_scroll_axis == SCROLL_Y) {
        axis_max = bmp.h - lb.size.h;
    } else {
        return false;
    }
    if (axis_max <= 0) return false;

    int old = s_scroll_pos;
    s_scroll_pos += delta;
    if (s_scroll_pos < 0) s_scroll_pos = 0;
    if (s_scroll_pos > axis_max) s_scroll_pos = axis_max;
    if (s_scroll_pos != old) {
        layer_mark_dirty(s_comic_layer);
        return true;
    }
    return false;                        // already at an end
}

static void manual_tick(void *data);

static void manual_tick(void *data) {
    s_manual_timer = NULL;
    if (s_manual_delta == 0) return;
    advance_scroll_by(s_manual_delta * MANUAL_STEP_PX);
    // Re-arm regardless of whether we moved — cheap, and makes ramp-release
    // more robust. The up-handler cancels us.
    s_manual_timer = app_timer_register(MANUAL_INTERVAL_MS, manual_tick, NULL);
}

static void manual_start(int direction) {
    if (!s_image_ready || !s_comic_bitmap) return;
    if (s_scroll_axis == SCROLL_NONE) return;
    s_auto_scroll = false;
    stop_autoscroll();
    s_manual_delta = direction;          // -1 or +1
    if (!s_manual_timer) {
        // Fire once immediately for responsive feel, then the tick schedules
        // the continuing loop.
        advance_scroll_by(direction * MANUAL_STEP_PX);
        s_manual_timer = app_timer_register(MANUAL_INTERVAL_MS, manual_tick, NULL);
    }
}

static void manual_stop(void) {
    s_manual_delta = 0;
    if (s_manual_timer) {
        app_timer_cancel(s_manual_timer);
        s_manual_timer = NULL;
    }
}

// ---------------------------------------------------------------------------
// Alt overlay
// ---------------------------------------------------------------------------

static void hide_alt(void *data) {
    s_alt_timer = NULL;
    if (s_alt_layer) layer_set_hidden(s_alt_layer, true);
}

static void show_alt(void) {
    if (!s_image_ready || !s_alt_layer) return;
    layer_mark_dirty(s_alt_layer);
    layer_set_hidden(s_alt_layer, false);
    if (s_alt_timer) app_timer_cancel(s_alt_timer);
    s_alt_timer = app_timer_register(ALT_OVERLAY_MS, hide_alt, NULL);
}

static void toggle_alt(void) {
    if (!s_alt_layer) return;
    if (layer_get_hidden(s_alt_layer)) {
        show_alt();
    } else {
        if (s_alt_timer) { app_timer_cancel(s_alt_timer); s_alt_timer = NULL; }
        layer_set_hidden(s_alt_layer, true);
    }
}

static void tap_handler(AccelAxisType axis, int32_t direction) {
    show_alt();
}

// ---------------------------------------------------------------------------
// Button handlers
// ---------------------------------------------------------------------------

static void up_down(ClickRecognizerRef ref, void *ctx)    { manual_start(-1); }
static void up_up(ClickRecognizerRef ref, void *ctx)      { manual_stop(); }
static void down_down(ClickRecognizerRef ref, void *ctx)  { manual_start(+1); }
static void down_up(ClickRecognizerRef ref, void *ctx)    { manual_stop(); }

static void select_click(ClickRecognizerRef ref, void *ctx) {
    DictionaryIterator *iter;
    if (app_message_outbox_begin(&iter) == APP_MSG_OK) {
        dict_write_uint8(iter, MESSAGE_KEY_REQUEST_RANDOM, 1);
        app_message_outbox_send();
    }
    strncpy(s_status_buf, "Loading random...", sizeof(s_status_buf));
    s_status_buf[sizeof(s_status_buf) - 1] = '\0';
    if (!s_image_ready) layer_mark_dirty(s_comic_layer);
    refresh_caption();
}

static void select_long_click(ClickRecognizerRef ref, void *ctx) {
    toggle_alt();
}

static void click_config_provider(void *context) {
    // Raw down/up events drive a timer loop for pixel-smooth scroll, instead
    // of the coarse jumps that window_single_repeating_click produces.
    window_raw_click_subscribe(BUTTON_ID_UP,   up_down,   up_up,   NULL);
    window_raw_click_subscribe(BUTTON_ID_DOWN, down_down, down_up, NULL);
    window_single_click_subscribe(BUTTON_ID_SELECT, select_click);
    window_long_click_subscribe(BUTTON_ID_SELECT, 500, select_long_click, NULL);
}

// ---------------------------------------------------------------------------
// AppMessage
// ---------------------------------------------------------------------------

static void handle_meta(DictionaryIterator *iter) {
    Tuple *w_t   = dict_find(iter, MESSAGE_KEY_IMG_WIDTH);
    Tuple *h_t   = dict_find(iter, MESSAGE_KEY_IMG_HEIGHT);
    Tuple *bpr_t = dict_find(iter, MESSAGE_KEY_IMG_BPR);
    Tuple *ct_t  = dict_find(iter, MESSAGE_KEY_CHUNK_TOTAL);
    Tuple *num_t = dict_find(iter, MESSAGE_KEY_COMIC_NUM);
    Tuple *ttl_t = dict_find(iter, MESSAGE_KEY_COMIC_TITLE);
    Tuple *alt_t = dict_find(iter, MESSAGE_KEY_COMIC_ALT);
    if (!w_t || !h_t || !bpr_t || !ct_t) return;

    s_img_w = w_t->value->int32;
    s_img_h = h_t->value->int32;
    s_img_bpr = bpr_t->value->int32;
    s_chunk_total = ct_t->value->int32;
    if (s_img_w <= 0 || s_img_w > MAX_IMG_W ||
        s_img_h <= 0 || s_img_h > MAX_IMG_H ||
        s_img_bpr <= 0 || s_img_bpr > MAX_BPR ||
        s_chunk_total <= 0 || s_chunk_total > MAX_CHUNKS) {
        APP_LOG(APP_LOG_LEVEL_ERROR,
                "meta out of bounds %dx%d bpr=%d chunks=%d (max %dx%d bpr=%d chunks=%d)",
                s_img_w, s_img_h, s_img_bpr, s_chunk_total,
                MAX_IMG_W, MAX_IMG_H, MAX_BPR, MAX_CHUNKS);
        return;
    }

    if (num_t) s_comic_num = num_t->value->int32;
    if (ttl_t) { strncpy(s_title_buf, ttl_t->value->cstring, sizeof(s_title_buf) - 1); s_title_buf[sizeof(s_title_buf)-1]='\0'; }
    if (alt_t) { strncpy(s_alt_buf,   alt_t->value->cstring, sizeof(s_alt_buf)   - 1); s_alt_buf[sizeof(s_alt_buf)-1]='\0'; }

    stop_autoscroll();
    if (s_comic_bitmap) { gbitmap_destroy(s_comic_bitmap); s_comic_bitmap = NULL; }
    s_comic_bitmap = gbitmap_create_blank(GSize(s_img_w, s_img_h), GBitmapFormat1Bit);
    if (!s_comic_bitmap) return;

    memset(s_chunk_mask, 0, sizeof(s_chunk_mask));
    s_chunks_received = 0;
    s_image_ready = false;
    s_scroll_pos = 0;
    s_scroll_dir = 1;
    s_scroll_pause = AUTOSCROLL_PAUSE_TICKS;
    s_auto_scroll = true;                           // re-enable for new comic
    if (s_img_w > s_viewport_w)      s_scroll_axis = SCROLL_X;
    else if (s_img_h > s_viewport_h) s_scroll_axis = SCROLL_Y;
    else                             s_scroll_axis = SCROLL_NONE;

    snprintf(s_status_buf, sizeof(s_status_buf), "Loading 0/%d", s_chunk_total);
    refresh_caption();
}

static void handle_chunk(DictionaryIterator *iter) {
    Tuple *idx_t  = dict_find(iter, MESSAGE_KEY_CHUNK_INDEX);
    Tuple *data_t = dict_find(iter, MESSAGE_KEY_CHUNK_DATA);
    if (!idx_t || !data_t || !s_comic_bitmap) return;

    int idx = idx_t->value->int32;
    if (idx < 0 || idx >= s_chunk_total) return;

    uint8_t *bits = gbitmap_get_data(s_comic_bitmap);
    int bytes_per_row = gbitmap_get_bytes_per_row(s_comic_bitmap);
    int total_bytes = bytes_per_row * s_img_h;
    int offset = idx * CHUNK_SIZE;
    int copy_len = data_t->length;
    if (offset + copy_len > total_bytes) copy_len = total_bytes - offset;
    if (copy_len <= 0) return;
    memcpy(bits + offset, data_t->value->data, copy_len);

    uint8_t m = 1 << (idx & 7);
    if (!(s_chunk_mask[idx >> 3] & m)) {
        s_chunk_mask[idx >> 3] |= m;
        s_chunks_received++;
    }

    if (s_chunks_received >= s_chunk_total) {
        s_image_ready = true;
        refresh_caption();
        layer_mark_dirty(s_comic_layer);
        if (s_scroll_axis != SCROLL_NONE) start_autoscroll();
    } else {
        snprintf(s_status_buf, sizeof(s_status_buf),
                 "Loading %d/%d", s_chunks_received, s_chunk_total);
        layer_mark_dirty(s_comic_layer);
        refresh_caption();
    }
}

static void inbox_received_callback(DictionaryIterator *iter, void *ctx) {
    Tuple *type_t = dict_find(iter, MESSAGE_KEY_MSG_TYPE);
    Tuple *status_t = dict_find(iter, MESSAGE_KEY_STATUS_MSG);
    if (status_t && !type_t) {
        strncpy(s_status_buf, status_t->value->cstring, sizeof(s_status_buf) - 1);
        s_status_buf[sizeof(s_status_buf) - 1] = '\0';
        if (!s_image_ready) layer_mark_dirty(s_comic_layer);
        refresh_caption();
        return;
    }
    if (!type_t) return;
    int type = type_t->value->int32;
    if (type == MSG_TYPE_META)       handle_meta(iter);
    else if (type == MSG_TYPE_CHUNK) handle_chunk(iter);
}

static void inbox_dropped_callback(AppMessageResult reason, void *ctx) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "inbox dropped: %d", (int)reason);
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

static void main_window_load(Window *window) {
    Layer *root = window_get_root_layer(window);
    GRect bounds = layer_get_bounds(root);
    window_set_background_color(window, GColorWhite);

    int comic_h = bounds.size.h - CAPTION_STRIP_H;
    s_viewport_w = bounds.size.w;
    s_viewport_h = comic_h;

    s_comic_layer = layer_create(GRect(0, 0, bounds.size.w, comic_h));
    layer_set_update_proc(s_comic_layer, comic_update_proc);
    layer_add_child(root, s_comic_layer);

    s_caption_layer = layer_create(GRect(0, comic_h, bounds.size.w, CAPTION_STRIP_H));
    layer_set_update_proc(s_caption_layer, caption_update_proc);
    layer_add_child(root, s_caption_layer);

    s_alt_layer = layer_create(bounds);
    layer_set_update_proc(s_alt_layer, alt_update_proc);
    layer_set_hidden(s_alt_layer, true);
    layer_add_child(root, s_alt_layer);
}

static void main_window_unload(Window *window) {
    if (s_alt_timer) { app_timer_cancel(s_alt_timer); s_alt_timer = NULL; }
    manual_stop();
    stop_autoscroll();
    layer_destroy(s_alt_layer);
    layer_destroy(s_caption_layer);
    layer_destroy(s_comic_layer);
    if (s_comic_bitmap) { gbitmap_destroy(s_comic_bitmap); s_comic_bitmap = NULL; }
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

static void init(void) {
    s_main_window = window_create();
    window_set_window_handlers(s_main_window, (WindowHandlers){
        .load = main_window_load,
        .unload = main_window_unload,
    });
    window_set_click_config_provider(s_main_window, click_config_provider);
    window_stack_push(s_main_window, true);

    accel_tap_service_subscribe(tap_handler);

    app_message_register_inbox_received(inbox_received_callback);
    app_message_register_inbox_dropped(inbox_dropped_callback);
    app_message_open(1024, 128);
}

static void deinit(void) {
    accel_tap_service_unsubscribe();
    window_destroy(s_main_window);
}

int main(void) {
    init();
    app_event_loop();
    deinit();
    return 0;
}
