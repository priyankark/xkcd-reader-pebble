/**
 * XKCD Daily
 *
 * Current XKCD comic streamed from the phone as a 1-bit dithered bitmap.
 */

#include <pebble.h>

#define MAX_IMG_W 400
#define MAX_IMG_H 500
#define MAX_BPR   52                   // ceil(400/8)=50 padded to 52
#define MAX_CHUNKS 64
#define TITLE_BUF_LEN 64
#define ALT_BUF_LEN 256
#define STATUS_BUF_LEN 32
#define CAPTION_BUF_LEN 80
#define ALT_OVERLAY_MS 6000

#define COMIC_VIEWPORT_W 200
#define COMIC_VIEWPORT_H 180
#define SCROLL_INTERVAL_MS 200
#define SCROLL_STEP_PX 2
#define SCROLL_PAUSE_TICKS 12      // ~2.4s hold at each end

typedef enum { SCROLL_NONE = 0, SCROLL_X, SCROLL_Y } ScrollAxis;

#define MSG_TYPE_META  1
#define MSG_TYPE_CHUNK 2

static Window *s_main_window;
static Layer *s_comic_layer;
static Layer *s_caption_layer;
static Layer *s_footer_layer;
static Layer *s_alt_layer;
static AppTimer *s_alt_timer = NULL;
static AppTimer *s_scroll_timer = NULL;

static int s_scroll_pos = 0;
static int s_scroll_dir = 1;
static int s_scroll_pause = 0;
static ScrollAxis s_scroll_axis = SCROLL_NONE;

static GBitmap *s_comic_bitmap = NULL;
static int s_img_w = 0;
static int s_img_h = 0;
static int s_img_bpr = 0;
static int s_chunk_total = 0;
static int s_chunks_received = 0;
static uint8_t s_chunk_mask[MAX_CHUNKS / 8];

static char s_title_buf[TITLE_BUF_LEN] = "";
static char s_alt_buf[ALT_BUF_LEN] = "";
static char s_caption_buf[CAPTION_BUF_LEN] = "";
static char s_status_buf[STATUS_BUF_LEN] = "Loading XKCD...";
static int s_comic_num = 0;
static bool s_image_ready = false;

static char s_time_buf[8] = "--:--";
static char s_date_buf[16] = "";
static int s_battery_pct = 100;
static bool s_battery_charging = false;

static void update_time_date(void) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    if (!t) return;
    strftime(s_time_buf, sizeof(s_time_buf),
             clock_is_24h_style() ? "%H:%M" : "%I:%M", t);
    strftime(s_date_buf, sizeof(s_date_buf), "%a %b %d", t);
}

static void battery_callback(BatteryChargeState state) {
    s_battery_pct = state.charge_percent;
    s_battery_charging = state.is_charging;
    if (s_footer_layer) layer_mark_dirty(s_footer_layer);
}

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
    }
}

static void scroll_tick(void *data);

static void start_scroll(void) {
    if (s_scroll_timer) return;
    s_scroll_timer = app_timer_register(SCROLL_INTERVAL_MS, scroll_tick, NULL);
}

static void stop_scroll(void) {
    if (s_scroll_timer) {
        app_timer_cancel(s_scroll_timer);
        s_scroll_timer = NULL;
    }
}

static void scroll_tick(void *data) {
    s_scroll_timer = NULL;
    if (!s_image_ready || !s_comic_bitmap || s_scroll_axis == SCROLL_NONE) return;

    GRect lb = layer_get_bounds(s_comic_layer);
    GSize bmp = gbitmap_get_bounds(s_comic_bitmap).size;
    int max_scroll = (s_scroll_axis == SCROLL_X)
        ? bmp.w - lb.size.w
        : bmp.h - lb.size.h;

    if (max_scroll <= 0) return;    // nothing to scroll, let timer stay stopped

    if (s_scroll_pause > 0) {
        s_scroll_pause--;
    } else {
        s_scroll_pos += s_scroll_dir * SCROLL_STEP_PX;
        if (s_scroll_pos >= max_scroll) {
            s_scroll_pos = max_scroll;
            s_scroll_dir = -1;
            s_scroll_pause = SCROLL_PAUSE_TICKS;
        } else if (s_scroll_pos <= 0) {
            s_scroll_pos = 0;
            s_scroll_dir = 1;
            s_scroll_pause = SCROLL_PAUSE_TICKS;
        }
        layer_mark_dirty(s_comic_layer);
    }

    s_scroll_timer = app_timer_register(SCROLL_INTERVAL_MS, scroll_tick, NULL);
}

static void caption_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);
    graphics_context_set_fill_color(ctx, GColorWhite);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    graphics_context_set_text_color(ctx, GColorBlack);
    GFont font = fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD);

    const char *text;
    if (s_image_ready && s_comic_num > 0) {
        text = s_caption_buf;
    } else {
        text = s_status_buf;
    }
    graphics_draw_text(ctx, text, font,
                       GRect(4, 2, bounds.size.w - 8, bounds.size.h),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);
}

static void alt_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);
    graphics_context_set_fill_color(ctx, GColorBlack);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    graphics_context_set_text_color(ctx, GColorWhite);
    GFont title_font = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
    GFont body_font  = fonts_get_system_font(FONT_KEY_GOTHIC_18);

    graphics_draw_text(ctx, s_caption_buf, title_font,
                       GRect(6, 4, bounds.size.w - 12, 24),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);

    graphics_context_set_stroke_color(ctx, GColorWhite);
    graphics_draw_line(ctx, GPoint(20, 30),
                       GPoint(bounds.size.w - 20, 30));

    graphics_draw_text(ctx, s_alt_buf[0] ? s_alt_buf : "(no alt text)",
                       body_font,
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

static void hide_alt(void *data) {
    s_alt_timer = NULL;
    if (s_alt_layer) layer_set_hidden(s_alt_layer, true);
    // Resume scrolling once the overlay is dismissed.
    if (s_image_ready && s_comic_bitmap) start_scroll();
}

static void tap_handler(AccelAxisType axis, int32_t direction) {
    if (!s_alt_layer) return;
    if (!s_image_ready) return;   // nothing to show yet
    layer_mark_dirty(s_alt_layer);
    layer_set_hidden(s_alt_layer, false);
    // Pause the scroll while alt text is on screen.
    stop_scroll();
    if (s_alt_timer) app_timer_cancel(s_alt_timer);
    s_alt_timer = app_timer_register(ALT_OVERLAY_MS, hide_alt, NULL);
}

static void footer_update_proc(Layer *layer, GContext *ctx) {
    GRect bounds = layer_get_bounds(layer);

    graphics_context_set_fill_color(ctx, GColorBlack);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    graphics_context_set_text_color(ctx, GColorWhite);
    GFont font_bold = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
    GFont font_sm   = fonts_get_system_font(FONT_KEY_GOTHIC_14);

    // Time (left, bold)
    graphics_draw_text(ctx, s_time_buf, font_bold,
                       GRect(4, -3, 56, bounds.size.h),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentLeft, NULL);

    // Date (center)
    graphics_draw_text(ctx, s_date_buf, font_sm,
                       GRect(60, 1, bounds.size.w - 120, bounds.size.h),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);

    // Battery icon + % on the right
    int bat_w = 18, bat_h = 9;
    int bat_y = (bounds.size.h - bat_h) / 2;
    int bat_x = bounds.size.w - bat_w - 4;

    graphics_context_set_stroke_color(ctx, GColorWhite);
    graphics_draw_rect(ctx, GRect(bat_x, bat_y, bat_w, bat_h));
    graphics_context_set_fill_color(ctx, GColorWhite);
    graphics_fill_rect(ctx, GRect(bat_x + bat_w, bat_y + 2, 2, bat_h - 4),
                       0, GCornerNone);

    int fill = ((bat_w - 2) * s_battery_pct) / 100;
    if (fill < 0) fill = 0;
    if (fill > bat_w - 2) fill = bat_w - 2;
    if (s_battery_charging) {
        graphics_context_set_fill_color(ctx, GColorYellow);
    } else if (s_battery_pct <= 20) {
        graphics_context_set_fill_color(ctx, GColorRed);
    } else {
        graphics_context_set_fill_color(ctx, GColorWhite);
    }
    if (fill > 0) {
        graphics_fill_rect(ctx, GRect(bat_x + 1, bat_y + 1, fill, bat_h - 2),
                           0, GCornerNone);
    }

    char pct[8];
    snprintf(pct, sizeof(pct), "%d%%", s_battery_pct);
    graphics_draw_text(ctx, pct, font_sm,
                       GRect(bat_x - 32, 1, 28, bounds.size.h),
                       GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentRight, NULL);
}

static void handle_meta(DictionaryIterator *iter) {
    Tuple *w_t    = dict_find(iter, MESSAGE_KEY_IMG_WIDTH);
    Tuple *h_t    = dict_find(iter, MESSAGE_KEY_IMG_HEIGHT);
    Tuple *bpr_t  = dict_find(iter, MESSAGE_KEY_IMG_BPR);
    Tuple *ct_t   = dict_find(iter, MESSAGE_KEY_CHUNK_TOTAL);
    Tuple *num_t  = dict_find(iter, MESSAGE_KEY_COMIC_NUM);
    Tuple *ttl_t  = dict_find(iter, MESSAGE_KEY_COMIC_TITLE);
    Tuple *alt_t  = dict_find(iter, MESSAGE_KEY_COMIC_ALT);

    if (!w_t || !h_t || !bpr_t || !ct_t) return;

    s_img_w       = w_t->value->int32;
    s_img_h       = h_t->value->int32;
    s_img_bpr     = bpr_t->value->int32;
    s_chunk_total = ct_t->value->int32;

    if (s_img_w <= 0 || s_img_w > MAX_IMG_W ||
        s_img_h <= 0 || s_img_h > MAX_IMG_H ||
        s_img_bpr <= 0 || s_img_bpr > MAX_BPR ||
        s_chunk_total <= 0 || s_chunk_total > MAX_CHUNKS) return;

    if (num_t) s_comic_num = num_t->value->int32;
    if (ttl_t) {
        strncpy(s_title_buf, ttl_t->value->cstring, sizeof(s_title_buf) - 1);
        s_title_buf[sizeof(s_title_buf) - 1] = '\0';
    }
    if (alt_t) {
        strncpy(s_alt_buf, alt_t->value->cstring, sizeof(s_alt_buf) - 1);
        s_alt_buf[sizeof(s_alt_buf) - 1] = '\0';
    }

    stop_scroll();
    if (s_comic_bitmap) {
        gbitmap_destroy(s_comic_bitmap);
        s_comic_bitmap = NULL;
    }
    s_comic_bitmap = gbitmap_create_blank(GSize(s_img_w, s_img_h),
                                          GBitmapFormat1Bit);
    if (!s_comic_bitmap) return;

    memset(s_chunk_mask, 0, sizeof(s_chunk_mask));
    s_chunks_received = 0;
    s_image_ready = false;
    s_scroll_pos = 0;
    s_scroll_dir = 1;
    s_scroll_pause = SCROLL_PAUSE_TICKS;
    if (s_img_w > COMIC_VIEWPORT_W) {
        s_scroll_axis = SCROLL_X;
    } else if (s_img_h > COMIC_VIEWPORT_H) {
        s_scroll_axis = SCROLL_Y;
    } else {
        s_scroll_axis = SCROLL_NONE;
    }

    snprintf(s_status_buf, sizeof(s_status_buf), "Loading 0/%d", s_chunk_total);
    layer_mark_dirty(s_footer_layer);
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
    int offset = idx * 512;
    int copy_len = data_t->length;
    if (offset + copy_len > total_bytes) copy_len = total_bytes - offset;
    if (copy_len <= 0) return;

    memcpy(bits + offset, data_t->value->data, copy_len);

    uint8_t mask_bit = 1 << (idx & 7);
    if (!(s_chunk_mask[idx >> 3] & mask_bit)) {
        s_chunk_mask[idx >> 3] |= mask_bit;
        s_chunks_received++;
    }

    if (s_chunks_received >= s_chunk_total) {
        s_image_ready = true;
        layer_mark_dirty(s_comic_layer);
        layer_mark_dirty(s_footer_layer);
        refresh_caption();
        // Start the scroll loop if we have anything to scroll.
        if (s_scroll_axis != SCROLL_NONE) start_scroll();
    } else {
        snprintf(s_status_buf, sizeof(s_status_buf),
                 "Loading %d/%d", s_chunks_received, s_chunk_total);
        layer_mark_dirty(s_footer_layer);
        refresh_caption();
    }
}

static void inbox_received_callback(DictionaryIterator *iter, void *ctx) {
    Tuple *type_t = dict_find(iter, MESSAGE_KEY_MSG_TYPE);
    Tuple *status_t = dict_find(iter, MESSAGE_KEY_STATUS_MSG);

    if (status_t && !type_t) {
        strncpy(s_status_buf, status_t->value->cstring,
                sizeof(s_status_buf) - 1);
        s_status_buf[sizeof(s_status_buf) - 1] = '\0';
        layer_mark_dirty(s_footer_layer);
        if (!s_image_ready && s_caption_layer) layer_mark_dirty(s_caption_layer);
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

static void outbox_failed_callback(DictionaryIterator *iter,
                                    AppMessageResult reason, void *ctx) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "outbox failed: %d", (int)reason);
}

static void tick_handler(struct tm *tick_time, TimeUnits units) {
    update_time_date();
    if (s_footer_layer) layer_mark_dirty(s_footer_layer);
    if (tick_time->tm_min == 0) {
        DictionaryIterator *iter;
        if (app_message_outbox_begin(&iter) == APP_MSG_OK) {
            dict_write_uint8(iter, MESSAGE_KEY_REQUEST_REFRESH, 1);
            app_message_outbox_send();
        }
    }
}

static void main_window_load(Window *window) {
    Layer *root = window_get_root_layer(window);
    GRect bounds = layer_get_bounds(root);

    window_set_background_color(window, GColorWhite);

    s_comic_layer = layer_create(GRect(0, 0, bounds.size.w, 180));
    layer_set_update_proc(s_comic_layer, comic_update_proc);
    layer_add_child(root, s_comic_layer);

    s_caption_layer = layer_create(GRect(0, 180, bounds.size.w, 25));
    layer_set_update_proc(s_caption_layer, caption_update_proc);
    layer_add_child(root, s_caption_layer);

    s_footer_layer = layer_create(GRect(0, 205, bounds.size.w, 23));
    layer_set_update_proc(s_footer_layer, footer_update_proc);
    layer_add_child(root, s_footer_layer);

    s_alt_layer = layer_create(bounds);
    layer_set_update_proc(s_alt_layer, alt_update_proc);
    layer_set_hidden(s_alt_layer, true);
    layer_add_child(root, s_alt_layer);

    update_time_date();
}

static void main_window_unload(Window *window) {
    if (s_alt_timer) {
        app_timer_cancel(s_alt_timer);
        s_alt_timer = NULL;
    }
    stop_scroll();
    layer_destroy(s_alt_layer);
    layer_destroy(s_footer_layer);
    layer_destroy(s_caption_layer);
    layer_destroy(s_comic_layer);
    if (s_comic_bitmap) {
        gbitmap_destroy(s_comic_bitmap);
        s_comic_bitmap = NULL;
    }
}

static void init(void) {
    s_main_window = window_create();
    window_set_window_handlers(s_main_window, (WindowHandlers){
        .load = main_window_load,
        .unload = main_window_unload,
    });
    window_stack_push(s_main_window, true);

    tick_timer_service_subscribe(MINUTE_UNIT, tick_handler);

    battery_state_service_subscribe(battery_callback);
    battery_callback(battery_state_service_peek());

    accel_tap_service_subscribe(tap_handler);

    app_message_register_inbox_received(inbox_received_callback);
    app_message_register_inbox_dropped(inbox_dropped_callback);
    app_message_register_outbox_failed(outbox_failed_callback);
    app_message_open(1024, 128);
}

static void deinit(void) {
    accel_tap_service_unsubscribe();
    battery_state_service_unsubscribe();
    tick_timer_service_unsubscribe();
    window_destroy(s_main_window);
}

int main(void) {
    init();
    app_event_loop();
    deinit();
    return 0;
}
