#include "app/ui_task.h"
#include "app/chart_util.h"
#include "app/config.h"
#include "app/format.h"
#include "app/history_data.h"
#include "app/logo_cache.h"
#include "app/logos.h"
#include "app/net_link.h"
#include "app/settings.h"
#include "app/stock_data.h"
#include "app/touch_ft5336.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cmsis_os.h"
#include "lvgl.h"
#include "app/watchdog.h"
#include "main.h"

#define FRAMEBUFFER_SIZE (LCD_WIDTH * LCD_HEIGHT * 2U)
/* Two full framebuffers in SDRAM for tear-free double buffering. FB0 is the
 * LTDC's initial buffer (0xC0000000). FB1 sits 512 KiB in, clear of FB0 and the
 * TLS/HTTP/web buffers (which live at 0xC0040000..0xC006D000 in stock_api.c /
 * web_task.c). LVGL renders into the back buffer; flush swaps the LTDC to it. */
#define FRAMEBUFFER_0 ((void *)(LCD_FB_BASE_ADDR))
#define FRAMEBUFFER_1 ((void *)(LCD_FB_BASE_ADDR + 0x00080000U))
#define STATUS_HEIGHT 28
#define ROW_HEIGHT 54
#define ROW_GAP 5
/* >4 symbols: two side-by-side columns of compact rows (4 per column fills
 * the 244 px list height), so up to APP_MAX_SYMBOLS=8 never scrolls. */
#define ROW_COMPACT_WIDTH ((LCD_WIDTH - 24) / 2)
#define SPARK_WIDTH 150
#define SPARK_HEIGHT 34

/* Detail screen layout (CYD detail_screen port, scaled to 480x272).
 * Screen pad 8 -> 464x256 content: header row, range-button row, then a
 * card holding the chart plus its Y-label gutter and X-label strip. */
#define DETAIL_PAD 8
#define DETAIL_CONTENT_W (LCD_WIDTH - 2 * DETAIL_PAD)
#define DETAIL_HEADER_H 40
#define DETAIL_BTN_ROW_H 26
#define DETAIL_CARD_Y (DETAIL_HEADER_H + 2 + DETAIL_BTN_ROW_H + 2)
#define DETAIL_CARD_H (LCD_HEIGHT - 2 * DETAIL_PAD - DETAIL_CARD_Y)
#define DETAIL_CARD_PAD 8
#define DETAIL_CHART_W (DETAIL_CONTENT_W - 2 * DETAIL_CARD_PAD)
#define DETAIL_CHART_H (DETAIL_CARD_H - 2 * DETAIL_CARD_PAD)
#define DETAIL_MAX_Y_TICKS 8
#define DETAIL_X_TICKS 4
/* Monotone-cubic smoothing density: output samples per input segment. */
#define DETAIL_CR_FACTOR 5
#define DETAIL_CR_MAX_OUT ((STOCK_SPARKLINE_MAX_POINTS - 1U) * DETAIL_CR_FACTOR + 1U)
#define DETAIL_MARKER_SIZE 8
#define DETAIL_NUM_RANGES 7

extern LTDC_HandleTypeDef hltdc;

typedef struct
{
  char symbol[APP_SYMBOL_LENGTH];
  lv_obj_t *row;
  lv_obj_t *badge;
  lv_obj_t *symbol_label;
  lv_obj_t *spark;
  lv_obj_t *price;
  lv_obj_t *change;
  bool logo_applied;   /* true once a real logo (bundled or fetched) is shown */
  int spark_w;         /* sparkline size depends on the row layout */
  int spark_h;
  size_t point_count;  /* points currently plotted (for the gradient fill) */
  lv_color_t spark_color;
  lv_point_precise_t points[STOCK_SPARKLINE_MAX_POINTS];
} market_row_t;

static market_row_t rows[APP_MAX_SYMBOLS];
static size_t row_count;
static bool rows_dirty;     /* rows were rebuilt and hold no prices yet */
static bool list_compact;   /* true when the list shows two columns */
static uint32_t settings_seen;
static lv_obj_t *list;
static lv_obj_t *link_label;
static lv_obj_t *eth_icon;     /* hand-drawn RJ45 jack; tracks link color */
static lv_obj_t *wifi_label;   /* dimmed placeholder until WiFi lands */
static lv_obj_t *updated_label;
static lv_obj_t *status_bar;
static lv_obj_t *title_label;
static lv_obj_t *moon_icon;    /* crescent = amber disc + bar-colored mask;
                                * mask hidden = full disc = sun (market open) */
static lv_obj_t *moon_mask;
static stock_session_t market_session;   /* drives title + night palette */
static lv_obj_t *net_info_panel;   /* modal connection-info popup */

/* Regular-session palette vs the purple-tinted "night" palette shown
 * while a pre-market or after-hours session is live (Revolut-style). */
#define DAY_SCREEN_BG     0x0B0F17
#define DAY_BAR_BG        0x07090D
#define DAY_ROW_BG        0x16202D
#define DAY_ROW_PRESSED   0x223349
#define NIGHT_SCREEN_BG   0x0D0A1E
#define NIGHT_BAR_BG      0x0A0718
#define NIGHT_ROW_BG      0x1C1836
#define NIGHT_ROW_PRESSED 0x2B2452

static bool theme_night(void)
{
  return market_session == STOCK_SESSION_PRE ||
         market_session == STOCK_SESSION_POST ||
         market_session == STOCK_SESSION_CLOSED;
}

static lv_color_t row_bg(void)
{
  return lv_color_hex(theme_night() ? NIGHT_ROW_BG : DAY_ROW_BG);
}

static lv_color_t row_bg_pressed(void)
{
  return lv_color_hex(theme_night() ? NIGHT_ROW_PRESSED : DAY_ROW_PRESSED);
}
static lv_obj_t *market_screen;
static lv_obj_t *detail_screen;
static lv_obj_t *detail_card;
static lv_obj_t *detail_price;
static lv_obj_t *detail_change;
static lv_obj_t *detail_holdings;
static lv_obj_t *detail_chart;
static lv_chart_series_t *detail_series;
static lv_obj_t *detail_spinner;
static lv_obj_t *detail_error_label;
static lv_obj_t *detail_marker;
static lv_obj_t *detail_y_labels[DETAIL_MAX_Y_TICKS];
static lv_obj_t *detail_x_labels[DETAIL_X_TICKS];
static lv_obj_t *detail_range_buttons[DETAIL_NUM_RANGES];
static char detail_symbol[APP_SYMBOL_LENGTH];
static uint32_t detail_history_generation;  /* generation of the in-flight request */
static uint32_t detail_done_generation;     /* last generation rendered or errored */
static bool detail_window_rendered;         /* a history window is on the chart */
/* detail_range_displayed = range whose data is on the chart;
 * detail_range_pending = range the user last tapped (highlight follows the
 * tap instantly, data catches up when the fetch lands). */
static int detail_range_displayed;
static int detail_range_pending;
static lv_color_t detail_line_color;
/* Auto-refresh: the displayed window is silently re-fetched each refresh
 * interval so the chart keeps moving while the screen stays up. A silent
 * fetch re-renders in place (no blank/spinner) and swallows errors. */
static bool detail_refresh_silent;          /* in-flight request is a refresh */
static uint32_t detail_request_tick;        /* when the last request was made */
static history_snapshot_t detail_history;   /* the window on the chart */

/* Geometry handed to the gradient area-fill draw callback (chart-local). */
static int detail_fill_n;
static int32_t detail_fill_x[DETAIL_CR_MAX_OUT];
static int32_t detail_fill_y[DETAIL_CR_MAX_OUT];
static int32_t detail_fill_bottom;
/* Market open/close divider x positions inside the extended-hours 1D
 * window (chart-local px); 0 dividers outside prepost mode. */
static int detail_divider_n;
static int32_t detail_divider_x[2];

/* 1D session views, picked from a dropdown opened by re-tapping the
 * active 1D button. FULL is the whole extended window with the open/
 * close dividers; the others zoom to one segment. A segment is offered
 * only once it has data, so during pre-market the dropdown stays shut. */
typedef enum
{
  DAY_VIEW_FULL = 0,
  DAY_VIEW_PRE,
  DAY_VIEW_MARKET,
  DAY_VIEW_POST,
} day_view_t;
static day_view_t detail_day_view;
static bool detail_day_market_ok;   /* regular session has data */
static bool detail_day_post_ok;     /* after-hours has data */
static lv_obj_t *detail_day_menu;   /* full-screen backdrop; NULL = closed */

/* Button label i shows range_labels[i]; the API gets range_api[i]. */
static const char *range_labels[DETAIL_NUM_RANGES] = {
  "1D", "1W", "1M", "6M", "1Y", "5Y", "Max"
};
static const char *range_api[DETAIL_NUM_RANGES] = {
  "1d", "1w", "1mo", "6mo", "1y", "5y", "max"
};
static const char *month_names[12] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
/* Y-axis tick steps; pick the smallest giving <= 5 intervals. */
static const float y_steps[] = {
  0.01f, 0.02f, 0.05f, 0.1f, 0.2f, 0.5f, 1, 2, 5, 10, 20, 25, 50, 100, 200,
  500, 1000, 2000, 5000, 10000, 20000, 50000, 100000, 200000   /* BTC, BRK-A */
};

static void update_detail(void);
static void create_detail_screen(const char *symbol);
static void spark_area_fill(lv_event_t *event);
static void render_history(const history_snapshot_t *history);

/* LVGL redraws an object whenever a label or style is set, even to the value it
 * already has. The status refresh runs twice a second, so compare first. */
static void set_text(lv_obj_t *label, const char *text)
{
  if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

static void set_text_color(lv_obj_t *obj, lv_color_t color)
{
  if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color))
  {
    lv_obj_set_style_text_color(obj, color, 0);
  }
}

static int local_offset(uint32_t epoch)
{
#if APP_EU_SUMMER_TIME
  return chart_util_eu_offset(epoch, APP_UTC_OFFSET_MINUTES);
#else
  (void)epoch;
  return APP_UTC_OFFSET_MINUTES;
#endif
}

static void row_clicked(lv_event_t *event)
{
  const market_row_t *market = lv_event_get_user_data(event);
  printf("[ui] row clicked: %s\r\n", market->symbol);
  create_detail_screen(market->symbol);
}

static void back_clicked(lv_event_t *event)
{
  (void)event;
  lv_screen_load(market_screen);
  lv_obj_delete_async(detail_screen);
  detail_screen = NULL;
  detail_card = NULL;
  detail_holdings = NULL;
  detail_chart = NULL;
  detail_series = NULL;
  detail_spinner = NULL;
  detail_error_label = NULL;
  detail_marker = NULL;
  detail_day_menu = NULL;   /* died with the screen */
  memset(detail_range_buttons, 0, sizeof(detail_range_buttons));
}

/* Highlight the pending (just-tapped) range button with the chart accent;
 * mute the rest. Tracking the PENDING index means the highlight acknowledges
 * the tap instantly, before the fetch completes. */
static void apply_range_styles(void)
{
  for (int i = 0; i < DETAIL_NUM_RANGES; ++i)
  {
    lv_obj_t *button = detail_range_buttons[i];
    if (button == NULL) continue;
    if (i == detail_range_pending)
    {
      lv_obj_set_style_bg_color(button, detail_line_color, 0);
      lv_obj_set_style_text_color(button, lv_color_hex(0x0B0F17), 0);
    }
    else
    {
      lv_obj_set_style_bg_color(button, lv_color_hex(0x263244), 0);
      lv_obj_set_style_text_color(button, lv_color_hex(0xE7EEF7), 0);
    }
  }
}

/* Blank the chart and pop the spinner so a range switch reads as "loading"
 * immediately, then queue the HTTPS fetch on the network task. */
static void start_history_fetch(void)
{
  detail_window_rendered = false;
  lv_chart_set_all_values(detail_chart, detail_series, LV_CHART_POINT_NONE);
  detail_fill_n = 0;
  detail_divider_n = 0;
  lv_obj_add_flag(detail_marker, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(detail_spinner, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(detail_spinner);
  lv_obj_invalidate(detail_chart);
  detail_refresh_silent = false;
  detail_request_tick = HAL_GetTick();
  detail_history_generation =
      history_data_request(detail_symbol, range_api[detail_range_pending]);
  printf("[ui] history range requested: %s\r\n",
         range_api[detail_range_pending]);
}

static void day_menu_close(void)
{
  if (detail_day_menu != NULL)
  {
    /* Async: close runs from the menu's own event callbacks. */
    lv_obj_delete_async(detail_day_menu);
    detail_day_menu = NULL;
  }
}

static void day_menu_backdrop_clicked(lv_event_t *event)
{
  (void)event;
  day_menu_close();
}

static void day_view_selected(lv_event_t *event)
{
  day_view_t view = (day_view_t)(uintptr_t)lv_event_get_user_data(event);
  day_menu_close();
  if (view == detail_day_view) return;
  detail_day_view = view;

  /* Re-render the already-fetched 1d snapshot; no network round-trip. */
  if (detail_window_rendered &&
      strcmp(detail_history.symbol, detail_symbol) == 0 &&
      strcmp(detail_history.range, "1d") == 0)
  {
    render_history(&detail_history);
  }
}

/* Session-view dropdown under the 1D button. Modal: a full-screen
 * transparent backdrop eats stray taps and closes the menu. */
static void open_day_menu(void)
{
  /* Nothing to choose before the regular session has data — during
   * pre-market the full window IS the pre-market view. */
  if (detail_day_menu != NULL || !detail_day_market_ok) return;

  static const char *view_names[] = {
    "Full day", "Pre-market", "Live market", "After hours"
  };
  int view_count = detail_day_post_ok ? 4 : 3;

  detail_day_menu = lv_obj_create(detail_screen);
  lv_obj_remove_style_all(detail_day_menu);
  lv_obj_set_size(detail_day_menu, LCD_WIDTH, LCD_HEIGHT);
  lv_obj_align(detail_day_menu, LV_ALIGN_TOP_LEFT, -DETAIL_PAD, -DETAIL_PAD);
  lv_obj_add_flag(detail_day_menu, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(detail_day_menu, day_menu_backdrop_clicked,
                      LV_EVENT_CLICKED, NULL);

  lv_obj_t *panel = lv_obj_create(detail_day_menu);
  lv_obj_set_size(panel, 150, view_count * 30 + 14);
  lv_obj_set_pos(panel, DETAIL_PAD,
                 DETAIL_PAD + DETAIL_HEADER_H + 2 + DETAIL_BTN_ROW_H + 2);
  lv_obj_set_style_bg_color(panel, lv_color_hex(0x1B2534), 0);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(panel, lv_color_hex(0x263244), 0);
  lv_obj_set_style_border_width(panel, 1, 0);
  lv_obj_set_style_radius(panel, 8, 0);
  lv_obj_set_style_pad_all(panel, 6, 0);
  lv_obj_set_style_pad_row(panel, 2, 0);
  lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
  lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

  for (int v = 0; v < view_count; ++v)
  {
    lv_obj_t *button = lv_button_create(panel);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, LV_PCT(100), 28);
    lv_obj_set_style_radius(button, 5, 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(button, &lv_font_montserrat_14, 0);
    bool current = v == (int)detail_day_view;
    lv_obj_set_style_bg_color(button, current ? detail_line_color
                                              : lv_color_hex(0x1B2534), 0);
    lv_obj_add_event_cb(button, day_view_selected, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)v);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, view_names[v]);
    lv_obj_set_style_text_color(label, current ? lv_color_hex(0x0B0F17)
                                               : lv_color_hex(0xE7EEF7), 0);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 8, 0);
  }
}

static void range_clicked(lv_event_t *event)
{
  int index = (int)(uintptr_t)lv_event_get_user_data(event);
  if (index < 0 || index >= DETAIL_NUM_RANGES) return;
  /* Ignore taps on the already-displayed range unless the last fetch
   * failed (the error label is up) — then the tap retries it. */
  if (index == detail_range_displayed &&
      lv_obj_has_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN))
  {
    /* Re-tapping the active 1D opens the session-view dropdown. */
    if (index == 0 && detail_window_rendered)
    {
      open_day_menu();
    }
    return;
  }
  detail_range_pending = index;
  apply_range_styles();
  start_history_fetch();
}

static void display_flush(lv_display_t *display, const lv_area_t *area,
                          uint8_t *pixels)
{
  (void)area;
  /* Double-buffered page flip: LVGL just finished rendering into `pixels`
   * (the back buffer). The new address goes into the layer's shadow
   * register and the LTDC applies it atomically in the next vertical
   * blanking (VBR reload), so a mid-scanout half-old/half-new frame is
   * impossible. (The old approach polled the ~0.6 ms VSYNC status bit at
   * 1 ms granularity, routinely missed it and fell back to an immediate
   * reload - the occasional visible tear.) VBR self-clears once applied;
   * waiting for that keeps LVGL from drawing into the buffer that is
   * still being scanned out. */
  if (lv_display_flush_is_last(display))
  {
    LTDC_LAYER(&hltdc, 0)->CFBAR = (uint32_t)pixels;
    hltdc.Instance->SRCR = LTDC_SRCR_VBR;
    uint32_t deadline = HAL_GetTick() + 40U;
    while ((hltdc.Instance->SRCR & LTDC_SRCR_VBR) != 0U)
    {
      if ((int32_t)(HAL_GetTick() - deadline) >= 0)
      {
        break;
      }
      /* Yield while waiting: a busy spin here once ate the timeslices
       * the TCP stack needed during animations. */
      osDelay(1);
    }
  }
  lv_display_flush_ready(display);
}

static lv_color_t brand_color(const char *symbol)
{
  if (strcmp(symbol, "AMD") == 0) return lv_color_hex(0xED1C24);
  if (strcmp(symbol, "NVDA") == 0) return lv_color_hex(0x76B900);
  if (strcmp(symbol, "MSFT") == 0) return lv_color_hex(0x00A4EF);
  if (strcmp(symbol, "AAPL") == 0) return lv_color_hex(0xA3AAAD);
  if (strcmp(symbol, "TSLA") == 0) return lv_color_hex(0xCC0000);

  uint32_t hash = 2166136261U;
  while (*symbol != '\0')
  {
    hash ^= (uint8_t)*symbol++;
    hash *= 16777619U;
  }
  static const uint32_t palette[] = {
    0x60A5FA, 0xA78BFA, 0xF472B6, 0xFB923C, 0x34D399, 0xFBBF24
  };
  return lv_color_hex(palette[hash % (sizeof(palette) / sizeof(palette[0]))]);
}

/* Compact rows stack [icon above name] on the left; full rows keep the
 * icon middle-left. `y_offset` shifts the badge off the vertical center
 * to make room for the name underneath. */
static void create_badge(market_row_t *market, int size, int y_offset)
{
  const int scale = (size * 256) / 48;   /* logos are 48px sources */

  /* AMD always uses the bundled white/green asset: the API serves the
   * near-black variant, which vanishes on the dark theme. */
  bool bundled_amd = strcmp(market->symbol, "AMD") == 0;
  const lv_image_dsc_t *api_logo =
      bundled_amd ? NULL : logo_cache_lookup(market->symbol);
  if (api_logo != NULL || bundled_amd)
  {
    market->badge = lv_image_create(market->row);
    lv_image_set_src(market->badge,
                     bundled_amd ? &logo_AMD : api_logo);
    lv_image_set_scale(market->badge, scale);
    lv_obj_set_size(market->badge, size, size);
    lv_obj_align(market->badge, LV_ALIGN_LEFT_MID, 0, y_offset);
    lv_obj_clear_flag(market->badge, LV_OBJ_FLAG_CLICKABLE);
    market->logo_applied = true;
    return;
  }

  market->badge = lv_obj_create(market->row);
  lv_obj_set_size(market->badge, size, size);
  lv_obj_align(market->badge, LV_ALIGN_LEFT_MID, 0, y_offset);
  lv_obj_set_style_radius(market->badge, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(market->badge, brand_color(market->symbol), 0);
  lv_obj_set_style_border_width(market->badge, 0, 0);
  lv_obj_set_style_pad_all(market->badge, 0, 0);
  lv_obj_clear_flag(market->badge, LV_OBJ_FLAG_SCROLLABLE);

  char initial[2] = { market->symbol[0], '\0' };
  lv_obj_t *label = lv_label_create(market->badge);
  lv_label_set_text(label, initial);
  lv_obj_set_style_text_color(label, lv_color_hex(0x0B0F17), 0);
  lv_obj_set_style_text_font(label, size <= 26 ? &lv_font_montserrat_14
                                               : &lv_font_montserrat_18, 0);
  lv_obj_center(label);
}

static void create_market_row(const char *symbol, market_row_t *market,
                              int width, int height, bool compact)
{
  memset(market, 0, sizeof(*market));
  snprintf(market->symbol, sizeof(market->symbol), "%s", symbol);

  market->row = lv_obj_create(list);
  lv_obj_set_size(market->row, width, height);
  lv_obj_set_style_bg_color(market->row, row_bg(), 0);
  lv_obj_set_style_bg_color(market->row, row_bg_pressed(), LV_STATE_PRESSED);
  lv_obj_set_style_border_width(market->row, 0, 0);
  lv_obj_set_style_radius(market->row, 8, 0);
  lv_obj_set_style_pad_hor(market->row, compact ? 7 : 8, 0);
  lv_obj_set_style_pad_ver(market->row, 7, 0);
  lv_obj_clear_flag(market->row, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(market->row, row_clicked, LV_EVENT_CLICKED, market);

  /* Compact rows stack icon over name on the left, freeing width for the
   * sparkline; full rows keep them side by side. */
  create_badge(market, compact ? 24 : 38, compact ? -8 : 0);

  market->symbol_label = lv_label_create(market->row);
  lv_label_set_text(market->symbol_label, symbol);
  lv_obj_set_style_text_color(market->symbol_label, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(market->symbol_label,
                             compact ? &lv_font_montserrat_14
                                     : &lv_font_montserrat_18, 0);
  if (compact)
  {
    lv_obj_align(market->symbol_label, LV_ALIGN_LEFT_MID, 0, 12);
  }
  else
  {
    lv_obj_align(market->symbol_label, LV_ALIGN_LEFT_MID, 48, 0);
  }

  /* Gradient sparkline in every layout; size adapts to the row. */
  market->spark_w = compact ? 84 : SPARK_WIDTH;
  market->spark_h = height - 20;
  if (market->spark_h < 16) market->spark_h = 16;
  if (market->spark_h > 48) market->spark_h = 48;
  market->spark = lv_line_create(market->row);
  lv_obj_set_size(market->spark, market->spark_w, market->spark_h);
  if (compact)
  {
    lv_obj_align(market->spark, LV_ALIGN_LEFT_MID, 56, 0);
  }
  else
  {
    lv_obj_align(market->spark, LV_ALIGN_CENTER, 22, 0);
  }
  lv_obj_set_style_line_width(market->spark, 2, 0);
  lv_obj_set_style_line_rounded(market->spark, true, 0);
  lv_obj_set_style_line_color(market->spark, lv_color_hex(0x8A98AD), 0);
  lv_obj_add_event_cb(market->spark, spark_area_fill,
                      LV_EVENT_DRAW_MAIN_BEGIN, market);

  market->price = lv_label_create(market->row);
  lv_label_set_text(market->price, "---.--");
  lv_obj_set_style_text_color(market->price, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(market->price,
                             compact ? &lv_font_montserrat_16
                                     : &lv_font_montserrat_18, 0);
  lv_obj_align(market->price, LV_ALIGN_TOP_RIGHT, 0, 0);

  market->change = lv_label_create(market->row);
  lv_label_set_text(market->change, "--.--%");
  lv_obj_set_style_text_color(market->change, lv_color_hex(0x8A98AD), 0);
  lv_obj_set_style_text_font(market->change, &lv_font_montserrat_14, 0);
  lv_obj_align(market->change, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
}

static void rebuild_rows(void)
{
  char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH];
  size_t count = settings_get_symbols(symbols);
  bool compact = count > 4U;
  list_compact = compact;

  lv_obj_clean(list);
  logo_cache_keep(symbols, count, detail_screen != NULL ? detail_symbol : NULL);
  row_count = count;
  rows_dirty = true;

  /* Rows are positioned manually and stretched so every count fills the
   * full list height - no dead space and nothing to scroll or pan.
   * <=4 symbols: one full-width column. 5-8: two balanced columns
   * (ceil(n/2) left, rest right); a column with fewer rows simply gets
   * taller rows. */
  const int usable_h = LCD_HEIGHT - STATUS_HEIGHT - 2 * ROW_GAP;
  if (!compact)
  {
    int height = (usable_h - ((int)count - 1) * ROW_GAP) / (int)count;
    for (size_t i = 0; i < count; ++i)
    {
      create_market_row(symbols[i], &rows[i], LCD_WIDTH - 12, height, false);
      lv_obj_set_pos(rows[i].row, 6, ROW_GAP + (int)i * (height + ROW_GAP));
    }
  }
  else
  {
    const size_t left_count = (count + 1U) / 2U;
    const int column_gap = LCD_WIDTH - 12 - 2 * ROW_COMPACT_WIDTH;
    for (size_t column = 0; column < 2U; ++column)
    {
      size_t first = column == 0U ? 0U : left_count;
      size_t column_rows = column == 0U ? left_count : count - left_count;
      if (column_rows == 0U) break;
      int height =
          (usable_h - ((int)column_rows - 1) * ROW_GAP) / (int)column_rows;
      int x = 6 + (int)column * (ROW_COMPACT_WIDTH + column_gap);
      for (size_t i = 0; i < column_rows; ++i)
      {
        size_t index = first + i;
        create_market_row(symbols[index], &rows[index], ROW_COMPACT_WIDTH,
                          height, true);
        lv_obj_set_pos(rows[index].row, x,
                       ROW_GAP + (int)i * (height + ROW_GAP));
      }
    }
  }
  settings_seen = settings_generation();
}

/* Subtle gradient under each row's sparkline (same rasterizer as the
 * detail chart). Drawn before the line so the line stays on top. */
static void spark_area_fill(lv_event_t *event)
{
  market_row_t *market = lv_event_get_user_data(event);
  if (market == NULL || market->point_count < 2U) return;
  lv_obj_t *line = lv_event_get_target_obj(event);
  lv_layer_t *layer = lv_event_get_layer(event);
  if (line == NULL || layer == NULL) return;

  /* Shared scratch: rows draw sequentially on the UI task. */
  static int32_t xs[STOCK_SPARKLINE_MAX_POINTS];
  static int32_t ys[STOCK_SPARKLINE_MAX_POINTS];
  for (size_t i = 0; i < market->point_count; ++i)
  {
    xs[i] = (int32_t)market->points[i].x;
    ys[i] = (int32_t)market->points[i].y;
  }
  lv_area_t coords;
  lv_obj_get_coords(line, &coords);
  chart_util_draw_polyline_fill(layer, xs, ys, (int)market->point_count,
                                coords.x1, coords.y1, market->spark_h,
                                market->spark_color, LV_OPA_40);
}

static void update_spark(market_row_t *market, const stock_snapshot_t *snapshot,
                         lv_color_t color)
{
  if (market->spark == NULL) return;
  if (snapshot->close_count < 2U)
  {
    market->point_count = 0;
    lv_line_set_points(market->spark, market->points, 0);
    return;
  }

  float minimum = snapshot->closes[0];
  float maximum = snapshot->closes[0];
  for (size_t i = 1; i < snapshot->close_count; ++i)
  {
    if (snapshot->closes[i] < minimum) minimum = snapshot->closes[i];
    if (snapshot->closes[i] > maximum) maximum = snapshot->closes[i];
  }
  float span = maximum - minimum;
  if (span < 0.001f) span = 1.0f;

  for (size_t i = 0; i < snapshot->close_count; ++i)
  {
    market->points[i].x = (lv_value_precise_t)
        ((i * (size_t)(market->spark_w - 2)) / (snapshot->close_count - 1U));
    market->points[i].y = (lv_value_precise_t)
        ((maximum - snapshot->closes[i]) * (float)(market->spark_h - 4) /
             span + 2.0f);
  }
  market->point_count = snapshot->close_count;
  market->spark_color = color;
  lv_line_set_points(market->spark, market->points, snapshot->close_count);
  lv_obj_set_style_line_color(market->spark, color, 0);
}

/* Swap the market screen between the day palette and the night palette,
 * retitle the status bar for the session and show the sun (open) or
 * crescent moon (pre/post/closed). No-op when the session hasn't changed. */
static void apply_market_theme(stock_session_t session)
{
  if (session == market_session) return;
  market_session = session;
  bool night = theme_night();

  lv_color_t screen_bg = lv_color_hex(night ? NIGHT_SCREEN_BG : DAY_SCREEN_BG);
  lv_color_t bar_bg = lv_color_hex(night ? NIGHT_BAR_BG : DAY_BAR_BG);
  lv_obj_set_style_bg_color(market_screen, screen_bg, 0);
  lv_obj_set_style_bg_color(list, screen_bg, 0);
  lv_obj_set_style_bg_color(status_bar, bar_bg, 0);
  for (size_t i = 0; i < row_count; ++i)
  {
    lv_obj_set_style_bg_color(rows[i].row, row_bg(), 0);
    lv_obj_set_style_bg_color(rows[i].row, row_bg_pressed(),
                              LV_STATE_PRESSED);
  }

  const char *title =
      session == STOCK_SESSION_PRE     ? "PREMARKET"
      : session == STOCK_SESSION_REGULAR ? "MARKET OPEN"
      : session == STOCK_SESSION_POST  ? "AFTER HOURS"
      : session == STOCK_SESSION_CLOSED ? "MARKET CLOSED"
                                        : "MARKETS";
  lv_label_set_text(title_label, title);
  printf("[ui] session: %s\r\n", title);

  if (session == STOCK_SESSION_UNKNOWN)
  {
    lv_obj_add_flag(moon_icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(moon_mask, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  /* Amber disc next to the title; at night the bar-colored mask carves it
   * into a crescent, in the open session the bare disc reads as a sun. */
  lv_obj_clear_flag(moon_icon, LV_OBJ_FLAG_HIDDEN);
  lv_obj_update_layout(status_bar);
  lv_obj_align_to(moon_icon, title_label, LV_ALIGN_OUT_LEFT_MID, -8, 0);
  if (night)
  {
    lv_obj_set_style_bg_color(moon_mask, bar_bg, 0);
    lv_obj_clear_flag(moon_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align_to(moon_mask, moon_icon, LV_ALIGN_CENTER, 4, -3);
  }
  else
  {
    lv_obj_add_flag(moon_mask, LV_OBJ_FLAG_HIDDEN);
  }
}

/* Swap placeholder badges for the real logos as they are fetched. */
static void update_logos(void)
{
  for (size_t row = 0; row < row_count; ++row)
  {
    if (!rows[row].logo_applied)
    {
      const lv_image_dsc_t *api_logo = logo_cache_lookup(rows[row].symbol);
      if (api_logo != NULL)
      {
        const int size = list_compact ? 24 : 38;
        lv_obj_delete(rows[row].badge);
        rows[row].badge = lv_image_create(rows[row].row);
        lv_image_set_src(rows[row].badge, api_logo);
        lv_image_set_scale(rows[row].badge, (size * 256) / 48);
        lv_obj_set_size(rows[row].badge, size, size);
        lv_obj_align(rows[row].badge, LV_ALIGN_LEFT_MID, 0,
                     list_compact ? -8 : 0);
        lv_obj_clear_flag(rows[row].badge, LV_OBJ_FLAG_CLICKABLE);
        rows[row].logo_applied = true;
        printf("[ui] logo applied: %s\r\n", rows[row].symbol);
      }
    }
  }
}

/* Holdings at the shown prices and at the previous close, from update_rows(). */
static float portfolio_total;
static float portfolio_prev;
static bool portfolio_any;
static bool quotes_any;
static uint32_t quotes_newest_ms;

/* Put new quotes and logos on the rows. Runs only when there are some. */
static void update_rows(void)
{
  static stock_snapshot_t stocks[APP_MAX_SYMBOLS];   /* 3 KB: off the stack */
  size_t stock_count = stock_data_get_all(stocks);
  float shares[APP_MAX_SYMBOLS];
  settings_get_shares(shares);
  portfolio_total = 0.0f;
  portfolio_prev = 0.0f;
  portfolio_any = false;
  quotes_any = false;
  quotes_newest_ms = 0;
  for (size_t i = 0; i < stock_count; ++i)
  {
    if (!stocks[i].fresh) continue;
    if (!quotes_any || (int32_t)(stocks[i].updated_ms - quotes_newest_ms) > 0)
    {
      quotes_newest_ms = stocks[i].updated_ms;
    }
    quotes_any = true;
  }

  /* Session comes from the first symbol that reported one; the watchlist
   * is US equities, so one symbol speaks for all. */
  stock_session_t session = STOCK_SESSION_UNKNOWN;
  for (size_t i = 0; i < stock_count; ++i)
  {
    if (!stocks[i].fresh || stocks[i].session == STOCK_SESSION_UNKNOWN)
    {
      continue;
    }
    session = stocks[i].session;
    break;
  }
  apply_market_theme(session);

  for (size_t row = 0; row < row_count; ++row)
  {
    const stock_snapshot_t *snapshot = NULL;
    for (size_t i = 0; i < stock_count; ++i)
    {
      if (strcmp(rows[row].symbol, stocks[i].symbol) == 0)
      {
        snapshot = &stocks[i];
        break;
      }
    }
    if (snapshot == NULL || !snapshot->fresh) continue;

    /* During pre/after-market the extended print owns the labels;
     * its change % is vs the regular close. */
    bool extended = snapshot->ext_state != STOCK_EXT_NONE;
    float shown_price = extended ? snapshot->ext_price : snapshot->last;
    float shown_pct = extended ? snapshot->ext_change_pct
                               : snapshot->change_pct;

    if (shares[row] > 0.0f)
    {
      portfolio_total += shares[row] * shown_price;
      /* Previous close backed out of the regular-session quote; the day
       * P/L then naturally includes any extended-hours move. */
      float prev_close = snapshot->change_pct > -100.0f
          ? snapshot->last / (1.0f + snapshot->change_pct / 100.0f)
          : snapshot->last;
      portfolio_prev += shares[row] * prev_close;
      portfolio_any = true;
    }

    char price[20], change[20], text[32];
    format_decimal_2(price, sizeof(price), shown_price, 0);
    format_decimal_2(change, sizeof(change), shown_pct, 1);
    lv_label_set_text(rows[row].price, price);
    snprintf(text, sizeof(text), "%s %s%%",
             shown_pct >= 0.0f ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, change);
    lv_label_set_text(rows[row].change, text);
    lv_color_t accent = shown_pct >= 0.0f
        ? lv_color_hex(0x4ADE80) : lv_color_hex(0xF87171);
    lv_obj_set_style_text_color(rows[row].change, accent, 0);
    update_spark(&rows[row], snapshot, accent);
  }
}

/* Link icons and the right side of the status bar; checked twice a second. */
static void update_status(void)
{
  static int shown_link = -1;
  /* Whichever link is carrying traffic lights up; the other dims. With
   * nothing up the wired icon goes red - that is the one the user can act
   * on by checking the cable. */
  net_link_kind_t link_kind = net_link_active();
  if ((int)link_kind != shown_link)
  {
    shown_link = (int)link_kind;
    lv_color_t active_color = lv_color_hex(0x4ADE80);
    lv_color_t idle_color = lv_color_hex(0x475569);
    lv_color_t down_color = lv_color_hex(0xF87171);

    lv_color_t eth_color = (link_kind == NET_LINK_ETH)  ? active_color
                         : (link_kind == NET_LINK_NONE) ? down_color
                                                        : idle_color;
    lv_label_set_text(link_label,
                      link_kind == NET_LINK_ETH  ? "Ethernet" :
                      link_kind == NET_LINK_WIFI ? "WiFi" : "Offline");
    lv_obj_set_style_text_color(link_label,
                                link_kind == NET_LINK_NONE ? down_color
                                                           : active_color, 0);
    lv_obj_set_style_text_color(wifi_label, link_kind == NET_LINK_WIFI
                                                ? active_color : idle_color, 0);
    lv_obj_set_style_border_color(eth_icon, eth_color, 0);
    for (uint32_t child = 0; child < lv_obj_get_child_count(eth_icon); ++child)
    {
      lv_obj_set_style_bg_color(lv_obj_get_child(eth_icon, (int32_t)child),
                                eth_color, 0);
    }
  }

  /* Portfolio total + day P/L. When refreshes stop landing (2 intervals +
   * slack) an amber stale warning takes the slot; with no quote at all it
   * says why, or "starting..." while the first try is still running. */
  char updated[40];
  const lv_color_t amber = lv_color_hex(0xFBBF24);
  char problem[STOCK_PROBLEM_LENGTH];
  stock_data_get_problem(problem);
  if (!quotes_any)
  {
    set_text(updated_label, problem[0] != '\0' ? problem : "starting...");
    set_text_color(updated_label, problem[0] != '\0' ? amber
                                                     : lv_color_hex(0x8A98AD));
    return;
  }

  uint32_t age = HAL_GetTick() - quotes_newest_ms;
  if (age > settings_get_refresh_seconds() * 2000U + 5000U)
  {
    /* Minutes are enough; a ticking seconds counter redraws for nothing. */
    if (age < 60000U) snprintf(updated, sizeof(updated), "stale");
    else snprintf(updated, sizeof(updated), "stale %lum",
                  (unsigned long)(age / 60000U));
    if (problem[0] != '\0')
    {
      size_t used = strlen(updated);
      snprintf(updated + used, sizeof(updated) - used, ": %s", problem);
    }
    set_text(updated_label, updated);
    set_text_color(updated_label, amber);
  }
  else if (portfolio_any && portfolio_prev > 0.0f)
  {
    float day_pl = (portfolio_total - portfolio_prev) / portfolio_prev * 100.0f;
    char pct[16];
    format_decimal_2(pct, sizeof(pct), day_pl >= 0.0f ? day_pl : -day_pl, 0);
    /* Whole dollars keep the status bar narrow even for large totals. */
    snprintf(updated, sizeof(updated), "$%lu %s%s%%",
             (unsigned long)(portfolio_total + 0.5f),
             day_pl >= 0.0f ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, pct);
    set_text(updated_label, updated);
    set_text_color(updated_label, day_pl >= 0.0f ? lv_color_hex(0x4ADE80)
                                                 : lv_color_hex(0xF87171));
  }
  else
  {
    set_text(updated_label, "");
  }
}

/* Gradient under the curve. Drawn on LV_EVENT_DRAW_MAIN_BEGIN so the
 * chart's own line renders on top of the fill. */
static void chart_area_fill(lv_event_t *event)
{
  if (detail_fill_n < 2) return;
  lv_obj_t *chart = lv_event_get_target_obj(event);
  lv_layer_t *layer = lv_event_get_layer(event);
  if (chart == NULL || layer == NULL) return;
  lv_area_t coords;
  lv_obj_get_coords(chart, &coords);
  chart_util_draw_polyline_fill(layer, detail_fill_x, detail_fill_y,
                                detail_fill_n, coords.x1, coords.y1,
                                detail_fill_bottom, detail_line_color,
                                LV_OPA_70);

  /* Faint verticals at market open/close inside the extended-hours window. */
  lv_draw_rect_dsc_t divider_dsc;
  lv_draw_rect_dsc_init(&divider_dsc);
  divider_dsc.bg_color = lv_color_hex(0x64748B);
  divider_dsc.bg_opa = LV_OPA_40;
  divider_dsc.border_width = 0;
  for (int i = 0; i < detail_divider_n; ++i)
  {
    lv_area_t r = { coords.x1 + detail_divider_x[i], coords.y1,
                    coords.x1 + detail_divider_x[i],
                    coords.y1 + detail_fill_bottom - 1 };
    lv_draw_rect(layer, &divider_dsc, &r);
  }
}

static float pick_y_step(float range)
{
  size_t count = sizeof(y_steps) / sizeof(y_steps[0]);
  if (range <= 0.0f) return 1.0f;
  for (size_t i = 0; i < count; ++i)
  {
    if (range / y_steps[i] <= 5.0f) return y_steps[i];
  }
  return y_steps[count - 1U];
}

static void render_history(const history_snapshot_t *history)
{
  size_t n = history->point_count;
  const float *closes = history->closes;
  const uint32_t *stamps = history->timestamps;
  if (n < 2U) return;

  bool progressive = strcmp(history->range, "1d") == 0;

  /* 1D session views: FULL keeps the whole extended window; the others
   * trim the points and axis to one segment. Availability follows the
   * data, and the view falls back to FULL when the bounds are missing
   * (older API, crypto) or the chosen segment has under two points. */
  uint32_t view_open = 0, view_close = 0;
  if (progressive)
  {
    uint32_t w_open = history->window_open, w_close = history->window_close;
    uint32_t s_open = history->session_open, s_close = history->session_close;
    uint32_t newest = stamps[n - 1U];
    bool have_bounds = s_open != 0U && s_close > s_open &&
                       w_open != 0U && w_close > w_open;
    detail_day_market_ok = have_bounds && newest >= s_open;
    detail_day_post_ok = have_bounds && newest > s_close;
    if (!detail_day_market_ok ||
        (detail_day_view == DAY_VIEW_POST && !detail_day_post_ok))
    {
      detail_day_view = DAY_VIEW_FULL;
    }
    if (detail_day_view != DAY_VIEW_FULL)
    {
      view_open = detail_day_view == DAY_VIEW_PRE      ? w_open
                  : detail_day_view == DAY_VIEW_MARKET ? s_open
                                                       : s_close;
      view_close = detail_day_view == DAY_VIEW_PRE      ? s_open
                   : detail_day_view == DAY_VIEW_MARKET ? s_close
                                                        : w_close;
      size_t i0 = 0, i1 = n;
      while (i0 < n && stamps[i0] < view_open) ++i0;
      while (i1 > i0 && stamps[i1 - 1U] > view_close) --i1;
      if (i1 - i0 >= 2U)
      {
        closes += i0;
        stamps += i0;
        n = i1 - i0;
      }
      else
      {
        detail_day_view = DAY_VIEW_FULL;
        view_open = 0;
        view_close = 0;
      }
    }
  }

  lv_obj_add_flag(detail_spinner, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN);

  float lo = closes[0], hi = closes[0];
  for (size_t i = 1; i < n; ++i)
  {
    if (closes[i] < lo) lo = closes[i];
    if (closes[i] > hi) hi = closes[i];
  }
  if (hi - lo < 0.01f)
  {
    hi = lo + 0.5f;
    lo -= 0.5f;
  }

  /* Snap the Y range to "nice" tick values: 4-6 ticks at a clean step. */
  float step = pick_y_step(hi - lo);
  float lo_snap = floorf(lo / step) * step;
  float hi_snap = ceilf(hi / step) * step;
  if (hi_snap <= lo_snap) hi_snap = lo_snap + step;
  int n_y_ticks = (int)lroundf((hi_snap - lo_snap) / step) + 1;
  if (n_y_ticks < 2) n_y_ticks = 2;
  if (n_y_ticks > DETAIL_MAX_Y_TICKS) n_y_ticks = DETAIL_MAX_Y_TICKS;

  /* Pass 1: format + measure the Y labels so the gutter fits the widest. */
  char text[40];
  int widest = 0;
  int label_h = 16;
  for (int j = 0; j < DETAIL_MAX_Y_TICKS; ++j)
  {
    lv_obj_t *label = detail_y_labels[j];
    if (j >= n_y_ticks)
    {
      lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    float value = hi_snap - (float)j * step;
    if (step >= 1.0f) snprintf(text, sizeof(text), "%d", (int)lroundf(value));
    else format_decimal_2(text, sizeof(text), value, 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(label);
    int w = lv_obj_get_width(label);
    if (w > widest) widest = w;
    int h = lv_obj_get_height(label);
    if (h > label_h) label_h = h;
  }

  int gutter = widest + 6;
  int pad_bottom = label_h + 4;
  int plot_w = DETAIL_CHART_W - gutter;
  int plot_h = DETAIL_CHART_H - pad_bottom;
  if (plot_w < 1) plot_w = 1;
  if (plot_h < 1) plot_h = 1;

  /* The chart shrinks so the gutter and X strip live outside its box. */
  lv_obj_set_pos(detail_chart, gutter, 0);
  lv_obj_set_size(detail_chart, plot_w, plot_h);
  lv_chart_set_axis_range(detail_chart, LV_CHART_AXIS_PRIMARY_Y,
                          (int32_t)(lo_snap * 100.0f),
                          (int32_t)(hi_snap * 100.0f));

  /* Pass 2: place Y labels in the gutter, digits right-aligned. */
  for (int j = 0; j < n_y_ticks; ++j)
  {
    int lh = lv_obj_get_height(detail_y_labels[j]);
    int lw = lv_obj_get_width(detail_y_labels[j]);
    int ly = (plot_h * j) / (n_y_ticks - 1) - lh / 2;
    if (ly < 0) ly = 0;
    if (ly + lh > plot_h) ly = plot_h - lh;
    int lx = (gutter - 4) - lw;
    if (lx < 0) lx = 0;
    lv_obj_set_pos(detail_y_labels[j], lx, ly);
  }

  /* Monotone cubic smoothing — no Catmull-Rom overshoot on noisy closes. */
  static float smooth[DETAIL_CR_MAX_OUT];
  int out_n = ((int)n - 1) * DETAIL_CR_FACTOR + 1;
  if (out_n > (int)DETAIL_CR_MAX_OUT) out_n = (int)DETAIL_CR_MAX_OUT;
  chart_util_monotone_cubic(closes, n, smooth, (size_t)out_n,
                            DETAIL_CR_FACTOR);

  float span = hi_snap - lo_snap;
  if (span <= 0.0f) span = 1.0f;

  /* Progressive 1D: the X axis spans the WHOLE trading day and the line
   * fills only the elapsed part (Revolut-style). With prepost=1 the API
   * hands back window_open/window_close (04:00-20:00 ET) as the axis and
   * keeps session_open/close at the regular bounds for the dividers;
   * a segment view narrows the axis to its own bounds, and older
   * responses fall back to the regular session as the axis. Other
   * ranges fill the full width. */
  static float slot_value[DETAIL_CR_MAX_OUT];
  int total_slots, active_n;
  uint32_t axis_open = 0, axis_close = 0;
  if (progressive)
  {
    if (view_open != 0U)
    {
      axis_open = view_open;
      axis_close = view_close;
    }
    else
    {
      axis_open = history->window_open;
      axis_close = history->window_close;
    }
    if (axis_open == 0U || axis_close <= axis_open)
    {
      axis_open = history->session_open;
      axis_close = history->session_close;
    }
    uint32_t first_ts = stamps[0];
    uint32_t last_ts = stamps[n - 1U];
    if (axis_open == 0U || axis_close <= axis_open)
    {
      /* API omitted all bounds: assume a 6.5 h regular US session
       * starting at the first data point. */
      axis_open = first_ts != 0U ? first_ts : last_ts;
      axis_close = axis_open + 23400U;
    }
    float fraction = 1.0f;
    if (axis_close > axis_open && last_ts > 0U)
    {
      fraction = (float)(last_ts - axis_open) /
                 (float)(axis_close - axis_open);
    }
    if (fraction < 0.02f) fraction = 0.02f;   /* always show a sliver */
    if (fraction > 1.0f) fraction = 1.0f;

    total_slots = (int)DETAIL_CR_MAX_OUT;
    active_n = (int)lroundf(fraction * (float)(total_slots - 1)) + 1;
    if (active_n < 2) active_n = 2;
    if (active_n > total_slots) active_n = total_slots;

    /* Resample the smoothed curve into the elapsed slots by time, so moves sit
     * under the right hour and match the open/close dividers. Thin pre-market
     * trading leaves gaps; spreading points evenly shifted everything after
     * them. Without usable timestamps fall back to even spacing. */
    bool timed = last_ts > first_ts && first_ts != 0U && last_ts > axis_open;
    for (size_t i = 1; timed && i < n; ++i)
    {
      if (stamps[i] < stamps[i - 1U]) timed = false;
    }
    size_t seg = 0;
    for (int i = 0; i < active_n; ++i)
    {
      float pos = (float)i / (float)(active_n - 1) * (float)(out_n - 1);
      if (timed)
      {
        uint32_t at = axis_open + (uint32_t)(((uint64_t)(last_ts - axis_open) *
                                              (uint32_t)i) /
                                             (uint32_t)(active_n - 1));
        if (at < first_ts) at = first_ts;   /* before the first trade: flat */
        while (seg + 2U < n && stamps[seg + 1U] <= at) ++seg;
        uint32_t gap = stamps[seg + 1U] - stamps[seg];
        float part = gap > 0U ? (float)(at - stamps[seg]) / (float)gap : 0.0f;
        if (part > 1.0f) part = 1.0f;
        pos = ((float)seg + part) * (float)DETAIL_CR_FACTOR;
        if (pos > (float)(out_n - 1)) pos = (float)(out_n - 1);
      }
      int i0 = (int)pos;
      int i1 = (i0 + 1 < out_n) ? i0 + 1 : i0;
      float fr = pos - (float)i0;
      slot_value[i] = smooth[i0] * (1.0f - fr) + smooth[i1] * fr;
    }
  }
  else
  {
    total_slots = out_n;
    active_n = out_n;
    for (int i = 0; i < out_n; ++i) slot_value[i] = smooth[i];
  }

  lv_chart_set_point_count(detail_chart, (uint32_t)total_slots);
  for (int i = 0; i < total_slots; ++i)
  {
    lv_chart_set_series_value_by_id(
        detail_chart, detail_series, (uint32_t)i,
        i < active_n ? (int32_t)(slot_value[i] * 100.0f)
                     : LV_CHART_POINT_NONE);
  }

  /* Fill polygon geometry (chart-local px) for the gradient callback. */
  detail_fill_n = active_n;
  detail_fill_bottom = plot_h;
  for (int i = 0; i < active_n; ++i)
  {
    detail_fill_x[i] = (plot_w * i) / (total_slots - 1);
    float ynorm = 1.0f - (slot_value[i] - lo_snap) / span;
    int y = (int)lroundf(ynorm * (float)plot_h);
    if (y < 0) y = 0;
    if (y > plot_h) y = plot_h;
    detail_fill_y[i] = y;
  }

  /* Market open/close dividers, only when the axis is the wider extended
   * window (a divider at the very edge of a session-only axis is noise). */
  detail_divider_n = 0;
  if (progressive && axis_close > axis_open)
  {
    uint32_t bounds[2] = { history->session_open, history->session_close };
    for (int i = 0; i < 2; ++i)
    {
      if (bounds[i] > axis_open && bounds[i] < axis_close)
      {
        detail_divider_x[detail_divider_n++] =
            (int32_t)(((uint64_t)plot_w * (bounds[i] - axis_open)) /
                      (axis_close - axis_open));
      }
    }
  }

  lv_chart_refresh(detail_chart);

  /* Header reflects the displayed window: last close + window % change.
   * 1D is the exception: like the list rows it compares against the
   * previous session close (the prepost history response carries it as
   * prev_close; older responses fall back to deriving it from the live
   * quote), so a gap-down day that climbs off the open still reads red. */
  stock_snapshot_t live;
  bool have_live = stock_data_get_symbol(history->symbol, &live) &&
                   live.fresh;
  float first = closes[0];
  float last = closes[n - 1U];
  float change = first != 0.0f ? (last - first) / first * 100.0f : 0.0f;
  if (progressive)
  {
    float prev_close = history->prev_close;
    if (prev_close <= 0.0f && have_live && live.change_pct > -100.0f)
    {
      prev_close = live.last / (1.0f + live.change_pct / 100.0f);
    }
    if (prev_close > 0.0f)
    {
      change = (last - prev_close) / prev_close * 100.0f;
    }
  }
  bool up = change >= 0.0f;

  /* The header price stays on the live quote (extended-hours print when
   * one is active) so a silent chart refresh doesn't stomp it back to
   * the session close; the window's last point is only the fallback
   * before the first quote lands. */
  float header_price = last;
  if (have_live)
  {
    header_price = live.ext_state != STOCK_EXT_NONE ? live.ext_price
                                                    : live.last;
  }

  char number[20];
  format_decimal_2(number, sizeof(number), header_price, 0);
  lv_label_set_text(detail_price, number);
  format_decimal_2(number, sizeof(number), change, 1);
  snprintf(text, sizeof(text), "%s %s%%",
           up ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, number);
  lv_label_set_text(detail_change, text);

  lv_color_t accent = up ? lv_color_hex(0x4ADE80) : lv_color_hex(0xF87171);
  lv_obj_set_style_text_color(detail_change, accent, 0);
  detail_line_color = accent;
  lv_chart_set_series_color(detail_chart, detail_series, accent);

  /* X-axis labels reflect the requested range, not the API interval.
   * 1d -> clock-time ticks across the axis window so the axis covers the
   * whole day regardless of elapsed time; on the extended-hours window
   * the two middle ticks snap to market open/close (the divider lines),
   * so they read the real session times instead of arbitrary evenly
   * spaced ones. Other ranges sample dates from the points, last tick
   * anchored to the newest point. */
  int32_t tick_x[DETAIL_X_TICKS];
  for (int k = 0; k < DETAIL_X_TICKS; ++k)
  {
    tick_x[k] = (plot_w * k) / (DETAIL_X_TICKS - 1);
  }
  if (progressive)
  {
    uint32_t axis_span = axis_close - axis_open;
    uint32_t tick_t[DETAIL_X_TICKS];
    for (int k = 0; k < DETAIL_X_TICKS; ++k)
    {
      tick_t[k] = axis_open +
          (uint32_t)(((uint64_t)axis_span * (uint32_t)k) /
                     (uint32_t)(DETAIL_X_TICKS - 1));
    }
    if (detail_divider_n == 2 && DETAIL_X_TICKS == 4)
    {
      tick_t[1] = history->session_open;
      tick_x[1] = detail_divider_x[0];
      tick_t[2] = history->session_close;
      tick_x[2] = detail_divider_x[1];
    }
    for (int k = 0; k < DETAIL_X_TICKS; ++k)
    {
      chart_civil_t civil;
      chart_util_epoch_to_civil(tick_t[k], local_offset(tick_t[k]), &civil);
      snprintf(text, sizeof(text), "%02d:%02d", civil.hour, civil.minute);
      lv_label_set_text(detail_x_labels[k], text);
    }
  }
  else
  {
    /* Pick the date format from the window's wall-time span: years-wide
     * windows label years, medium ones month+year, short ones day+month. */
    long span_days = 0;
    if (stamps[0] > 0U && stamps[n - 1U] > stamps[0])
    {
      span_days = (long)((stamps[n - 1U] - stamps[0]) / 86400U);
    }
    for (int k = 0; k < DETAIL_X_TICKS; ++k)
    {
      size_t index = ((n - 1U) * (size_t)k) / (size_t)(DETAIL_X_TICKS - 1);
      uint32_t t = stamps[index];
      if (t == 0U)
      {
        lv_label_set_text(detail_x_labels[k], "");
        continue;
      }
      chart_civil_t civil;
      chart_util_epoch_to_civil(t, local_offset(t), &civil);
      if (span_days > 730)
      {
        snprintf(text, sizeof(text), "%d", civil.year);
      }
      else if (span_days > 365)
      {
        snprintf(text, sizeof(text), "%s %02d",
                 month_names[civil.month - 1], civil.year % 100);
      }
      else
      {
        snprintf(text, sizeof(text), "%02d %s", civil.day,
                 month_names[civil.month - 1]);
      }
      lv_label_set_text(detail_x_labels[k], text);
    }
  }
  /* Place the X labels under the plot, centered on their tick. */
  for (int k = 0; k < DETAIL_X_TICKS; ++k)
  {
    lv_obj_t *label = detail_x_labels[k];
    int x_px = gutter + tick_x[k];
    lv_obj_update_layout(label);
    int lw = lv_obj_get_width(label);
    int lh = lv_obj_get_height(label);
    int lx = x_px - lw / 2;
    if (lx < 0) lx = 0;
    if (lx + lw > DETAIL_CHART_W) lx = DETAIL_CHART_W - lw;
    int ly = plot_h + (pad_bottom - lh) / 2;
    if (ly < plot_h) ly = plot_h;
    lv_obj_set_pos(label, lx, ly);
  }

  /* Current-price marker dot at the line's right end. */
  lv_obj_set_style_bg_color(detail_marker, accent, 0);
  lv_obj_clear_flag(detail_marker, LV_OBJ_FLAG_HIDDEN);
  lv_obj_update_layout(detail_chart);
  lv_point_t tip;
  lv_chart_get_point_pos_by_id(detail_chart, detail_series,
                               (uint32_t)(active_n - 1), &tip);
  int dot_x = tip.x - DETAIL_MARKER_SIZE / 2;
  int dot_y = tip.y - DETAIL_MARKER_SIZE / 2;
  if (dot_x < 0) dot_x = 0;
  if (dot_x > plot_w - DETAIL_MARKER_SIZE) dot_x = plot_w - DETAIL_MARKER_SIZE;
  if (dot_y < 0) dot_y = 0;
  if (dot_y > plot_h - DETAIL_MARKER_SIZE) dot_y = plot_h - DETAIL_MARKER_SIZE;
  lv_obj_set_pos(detail_marker, dot_x, dot_y);

  /* New data is on screen: the highlighted button now matches the chart. */
  detail_window_rendered = true;
  detail_range_displayed = detail_range_pending;
  apply_range_styles();
}

static void update_detail(void)
{
  if (detail_screen == NULL) return;

  /* Live quote keeps the header price fresh; the day-change % shows only
   * until a history window renders (then the window % owns the label). */
  static stock_snapshot_t live;
  if (stock_data_get_symbol(detail_symbol, &live) && live.fresh)
  {
    bool extended = live.ext_state != STOCK_EXT_NONE;
    float live_price = extended ? live.ext_price : live.last;
    char price[20];
    format_decimal_2(price, sizeof(price), live_price, 0);
    set_text(detail_price, price);

    /* Holdings line tracks the live quote. */
    char symbols[APP_MAX_SYMBOLS][APP_SYMBOL_LENGTH];
    float shares[APP_MAX_SYMBOLS];
    size_t symbol_count = settings_get_symbols(symbols);
    settings_get_shares(shares);
    float quantity = 0.0f;
    for (size_t s = 0; s < symbol_count; ++s)
    {
      if (strcmp(symbols[s], detail_symbol) == 0)
      {
        quantity = shares[s];
        break;
      }
    }
    if (quantity > 0.0f)
    {
      char quantity_text[20], value_text[20], holdings[48];
      format_decimal_2(quantity_text, sizeof(quantity_text), quantity, 0);
      format_decimal_2(value_text, sizeof(value_text),
                       quantity * live_price, 0);
      snprintf(holdings, sizeof(holdings), "%s sh = $%s", quantity_text,
               value_text);
      set_text(detail_holdings, holdings);
    }
    else
    {
      set_text(detail_holdings, "");
    }

    if (!detail_window_rendered)
    {
      float live_pct = extended ? live.ext_change_pct : live.change_pct;
      char pct[20], text[32];
      format_decimal_2(pct, sizeof(pct), live_pct, 1);
      snprintf(text, sizeof(text), "%s %s%%",
               live_pct >= 0.0f ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, pct);
      set_text(detail_change, text);
      set_text_color(detail_change, live_pct >= 0.0f ? lv_color_hex(0x4ADE80)
                                                     : lv_color_hex(0xF87171));
    }
  }

  /* Window on screen and no fetch in flight: silently re-request it once
   * per refresh interval so the chart tracks the live session. The same goes
   * for a failed first fetch, so the chart appears once the server is back. */
  if ((detail_window_rendered ||
       !lv_obj_has_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN)) &&
      detail_done_generation == detail_history_generation &&
      HAL_GetTick() - detail_request_tick >=
          settings_get_refresh_seconds() * 1000U)
  {
    detail_refresh_silent = true;
    detail_request_tick = HAL_GetTick();
    detail_history_generation =
        history_data_request(detail_symbol, range_api[detail_range_displayed]);
  }

  static history_snapshot_t history;
  if (!history_data_get(&history)) return;
  if (history.generation != detail_history_generation) return;
  if (strcmp(history.symbol, detail_symbol) != 0) return;
  if (detail_done_generation == history.generation) return;

  if (history.error)
  {
    detail_done_generation = history.generation;
    /* A failed silent refresh keeps the stale window on screen; the next
     * interval retries. Only a user-initiated fetch surfaces the error. */
    if (detail_refresh_silent)
    {
      printf("[ui] silent history refresh failed: %s\r\n", history.status);
      return;
    }
    lv_obj_add_flag(detail_spinner, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(detail_error_label,
                      history.status[0] != '\0' ? history.status : "no data");
    lv_obj_clear_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN);
    /* Revert the highlight to the still-displayed range; a retap of the
     * failed button re-issues the fetch. */
    detail_range_pending = detail_range_displayed;
    apply_range_styles();
    return;
  }
  if (!history.fresh) return;

  detail_done_generation = history.generation;
  detail_history = history;
  render_history(&detail_history);
  printf("[ui] %s %s rendered: %u points\r\n", history.symbol, history.range,
         (unsigned)history.point_count);
}

static void net_info_close(lv_event_t *event)
{
  (void)event;
  if (net_info_panel != NULL)
  {
    lv_obj_delete_async(net_info_panel);
    net_info_panel = NULL;
  }
}

/* Tap on the status-bar link icon: modal popup with connection details.
 * Lives on the top layer so it floats above whichever screen is active;
 * tapping anywhere dismisses it. */
static void link_clicked(lv_event_t *event)
{
  (void)event;
  if (net_info_panel != NULL) return;

  net_info_panel = lv_obj_create(lv_layer_top());
  lv_obj_set_size(net_info_panel, LCD_WIDTH, LCD_HEIGHT);
  lv_obj_set_pos(net_info_panel, 0, 0);
  lv_obj_set_style_bg_color(net_info_panel, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(net_info_panel, LV_OPA_60, 0);
  lv_obj_set_style_border_width(net_info_panel, 0, 0);
  lv_obj_set_style_radius(net_info_panel, 0, 0);
  lv_obj_clear_flag(net_info_panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(net_info_panel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(net_info_panel, net_info_close, LV_EVENT_CLICKED, NULL);

  lv_obj_t *card = lv_obj_create(net_info_panel);
  lv_obj_set_size(card, 320, 216);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(0x121A25), 0);
  lv_obj_set_style_border_color(card, lv_color_hex(0x263244), 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_set_style_radius(card, 10, 0);
  lv_obj_set_style_pad_all(card, 14, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);   /* tap closes too */

  net_link_status_t link;
  net_link_get_status(&link);
  bool online = (link.kind != NET_LINK_NONE);

  lv_obj_t *title = lv_label_create(card);
  lv_label_set_text(title, link.kind == NET_LINK_WIFI
      ? LV_SYMBOL_WIFI "  WIFI" : LV_SYMBOL_WIFI "  ETHERNET");
  lv_obj_set_style_text_color(title, online
      ? lv_color_hex(0x4ADE80) : lv_color_hex(0xF87171), 0);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

  char text[300];
  snprintf(text, sizeof(text),
           "Link        %s\n"
           "IP          %s\n"
           "Gateway     %s\n"
           "Netmask     %s\n"
           "DNS         %s\n"
           "MAC         %s\n"
           "Web admin   http://%s/\n"
           "Uptime      %lus",
           link.link_up ? (link.bound ? "up (DHCP bound)" : "up (no lease)")
                        : "DOWN",
           link.bound ? link.ip : "-", link.gateway, link.netmask, link.dns,
           link.mac,
           link.bound ? link.ip : "-",
           (unsigned long)(HAL_GetTick() / 1000U));

  lv_obj_t *info = lv_label_create(card);
  lv_label_set_text(info, text);
  lv_obj_set_style_text_color(info, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(info, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_line_space(info, 4, 0);
  lv_obj_align(info, LV_ALIGN_TOP_LEFT, 0, 28);
}

static void create_market_screen(void)
{
  lv_obj_t *screen = lv_screen_active();
  market_screen = screen;
  lv_obj_set_style_bg_color(screen, lv_color_hex(0x0B0F17), 0);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(screen, 0, 0);

  lv_obj_t *bar = lv_obj_create(screen);
  status_bar = bar;
  lv_obj_set_size(bar, LCD_WIDTH, STATUS_HEIGHT);
  lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(bar, lv_color_hex(DAY_BAR_BG), 0);
  lv_obj_set_style_border_width(bar, 0, 0);
  lv_obj_set_style_radius(bar, 0, 0);
  lv_obj_set_style_pad_hor(bar, 8, 0);
  lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

  /* The symbol font has no RJ45 glyph, so the ethernet icon is drawn:
   * a port outline with three contact pins, recolored with link state. */
  eth_icon = lv_obj_create(bar);
  lv_obj_set_size(eth_icon, 16, 14);
  lv_obj_set_style_bg_opa(eth_icon, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(eth_icon, 2, 0);
  lv_obj_set_style_border_color(eth_icon, lv_color_hex(0x4ADE80), 0);
  lv_obj_set_style_radius(eth_icon, 3, 0);
  lv_obj_set_style_pad_all(eth_icon, 0, 0);
  lv_obj_align(eth_icon, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_clear_flag(eth_icon, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(eth_icon, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(eth_icon, link_clicked, LV_EVENT_CLICKED, NULL);
  for (int pin = 0; pin < 3; ++pin)
  {
    lv_obj_t *pin_obj = lv_obj_create(eth_icon);
    lv_obj_set_size(pin_obj, 2, 4);
    lv_obj_set_style_bg_color(pin_obj, lv_color_hex(0x4ADE80), 0);
    lv_obj_set_style_border_width(pin_obj, 0, 0);
    lv_obj_set_style_radius(pin_obj, 0, 0);
    lv_obj_align(pin_obj, LV_ALIGN_BOTTOM_MID, (pin - 1) * 4, 0);
    lv_obj_clear_flag(pin_obj, LV_OBJ_FLAG_CLICKABLE);
  }

  link_label = lv_label_create(bar);
  lv_label_set_text(link_label, "Ethernet");
  lv_obj_set_style_text_color(link_label, lv_color_hex(0x4ADE80), 0);
  /* Fixed width: the text switches between Ethernet/WiFi/Offline at runtime
   * and a shrink-to-fit label would drag the WiFi glyph left with it. */
  lv_obj_set_width(link_label, 64);
  lv_obj_align(link_label, LV_ALIGN_LEFT_MID, 22, 0);
  /* Tap the icon for the connection-info popup. */
  lv_obj_add_flag(link_label, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(link_label, 10);
  lv_obj_add_event_cb(link_label, link_clicked, LV_EVENT_CLICKED, NULL);

  /* Lights up green once the ESP-01 is the link carrying traffic. */
  wifi_label = lv_label_create(bar);
  lv_label_set_text(wifi_label, LV_SYMBOL_WIFI);
  lv_obj_set_style_text_color(wifi_label, lv_color_hex(0x475569), 0);
  lv_obj_align(wifi_label, LV_ALIGN_LEFT_MID, 94, 0);
  lv_obj_add_flag(wifi_label, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(wifi_label, 10);
  lv_obj_add_event_cb(wifi_label, link_clicked, LV_EVENT_CLICKED, NULL);

  title_label = lv_label_create(bar);
  lv_label_set_text(title_label, "MARKETS");
  lv_obj_set_style_text_color(title_label, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(title_label, &lv_font_montserrat_14, 0);
  lv_obj_align(title_label, LV_ALIGN_CENTER, 0, 0);

  /* Crescent moon for extended-hours sessions: an amber disc with a
   * bar-colored disc laid over it (no moon glyph in the symbol font).
   * Positioned next to the title by apply_market_theme(). */
  moon_icon = lv_obj_create(bar);
  lv_obj_set_size(moon_icon, 12, 12);
  lv_obj_set_style_radius(moon_icon, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(moon_icon, lv_color_hex(0xFBBF24), 0);
  lv_obj_set_style_border_width(moon_icon, 0, 0);
  lv_obj_set_style_pad_all(moon_icon, 0, 0);
  lv_obj_clear_flag(moon_icon, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(moon_icon, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(moon_icon, LV_OBJ_FLAG_HIDDEN);
  moon_mask = lv_obj_create(bar);
  lv_obj_set_size(moon_mask, 12, 12);
  lv_obj_set_style_radius(moon_mask, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(moon_mask, lv_color_hex(NIGHT_BAR_BG), 0);
  lv_obj_set_style_border_width(moon_mask, 0, 0);
  lv_obj_set_style_pad_all(moon_mask, 0, 0);
  lv_obj_clear_flag(moon_mask, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(moon_mask, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(moon_mask, LV_OBJ_FLAG_HIDDEN);

  updated_label = lv_label_create(bar);
  lv_label_set_text(updated_label, "starting...");
  lv_obj_set_style_text_color(updated_label, lv_color_hex(0x8A98AD), 0);
  lv_obj_align(updated_label, LV_ALIGN_RIGHT_MID, 0, 0);

  list = lv_obj_create(screen);
  lv_obj_set_size(list, LCD_WIDTH, LCD_HEIGHT - STATUS_HEIGHT);
  lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_pad_all(list, 0, 0);
  lv_obj_set_style_bg_color(list, lv_color_hex(0x0B0F17), 0);
  lv_obj_set_style_border_width(list, 0, 0);
  lv_obj_set_style_radius(list, 0, 0);
  /* Every layout fills the screen exactly - the list must never pan. */
  lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLLABLE);

  rebuild_rows();
}

static lv_obj_t *create_text_button(lv_obj_t *parent, const char *text,
                                    lv_event_cb_t callback, void *user_data)
{
  lv_obj_t *button = lv_button_create(parent);
  lv_obj_set_size(button, 48, 26);
  lv_obj_set_style_bg_color(button, lv_color_hex(0x263244), 0);
  lv_obj_set_style_bg_color(button, lv_color_hex(0xED1C24), LV_STATE_PRESSED);
  lv_obj_set_style_radius(button, 6, 0);
  lv_obj_set_style_pad_all(button, 0, 0);
  lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);

  lv_obj_t *label = lv_label_create(button);
  lv_label_set_text(label, text);
  lv_obj_set_style_text_color(label, lv_color_hex(0xE7EEF7), 0);
  lv_obj_center(label);
  return button;
}

static void create_detail_screen(const char *symbol)
{
  snprintf(detail_symbol, sizeof(detail_symbol), "%s", symbol);
  detail_window_rendered = false;
  detail_range_displayed = 0;
  detail_range_pending = 0;
  detail_fill_n = 0;
  detail_divider_n = 0;
  detail_day_view = DAY_VIEW_FULL;
  detail_day_market_ok = false;
  detail_day_post_ok = false;
  detail_line_color = lv_color_hex(0x4ADE80);

  detail_screen = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(detail_screen, lv_color_hex(0x0B0F17), 0);
  lv_obj_set_style_bg_opa(detail_screen, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(detail_screen, DETAIL_PAD, 0);
  /* Everything fits in 480x272 - never scroll the detail screen. */
  lv_obj_clear_flag(detail_screen, LV_OBJ_FLAG_SCROLLABLE);

  /* Compact single-row header:
   * [logo] [symbol] [price] [chg %] ...spacer... [back] */
  lv_obj_t *header = lv_obj_create(detail_screen);
  lv_obj_remove_style_all(header);
  lv_obj_set_size(header, DETAIL_CONTENT_W, DETAIL_HEADER_H);
  lv_obj_align(header, LV_ALIGN_TOP_LEFT, 0, 0);
  lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(header, 8, 0);
  lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

  /* AMD always uses the bundled white/green asset (the API's PNG is
   * near-black); others prefer the fetched logo, then an initial badge. */
  bool bundled_amd = strcmp(symbol, "AMD") == 0;
  const lv_image_dsc_t *api_logo =
      bundled_amd ? NULL : logo_cache_lookup(symbol);
  if (api_logo != NULL || bundled_amd)
  {
    lv_obj_t *logo = lv_image_create(header);
    lv_image_set_src(logo, bundled_amd ? &logo_AMD : api_logo);
    lv_image_set_scale(logo, 213);   /* 48px source -> 40px slot */
    lv_obj_set_size(logo, 40, 40);
  }
  else
  {
    lv_obj_t *badge = lv_obj_create(header);
    lv_obj_set_size(badge, 40, 40);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, brand_color(symbol), 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);

    char initial[2] = { symbol[0], '\0' };
    lv_obj_t *badge_label = lv_label_create(badge);
    lv_label_set_text(badge_label, initial);
    lv_obj_set_style_text_color(badge_label, lv_color_hex(0x0B0F17), 0);
    lv_obj_set_style_text_font(badge_label, &lv_font_montserrat_20, 0);
    lv_obj_center(badge_label);
  }

  lv_obj_t *symbol_label = lv_label_create(header);
  lv_label_set_text(symbol_label, symbol);
  lv_obj_set_style_text_color(symbol_label, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(symbol_label, &lv_font_montserrat_20, 0);

  detail_price = lv_label_create(header);
  lv_label_set_text(detail_price, "---.--");
  lv_obj_set_style_text_color(detail_price, lv_color_hex(0xE7EEF7), 0);
  lv_obj_set_style_text_font(detail_price, &lv_font_montserrat_20, 0);

  detail_change = lv_label_create(header);
  lv_label_set_text(detail_change, "--.--%");
  lv_obj_set_style_text_color(detail_change, lv_color_hex(0x8A98AD), 0);
  lv_obj_set_style_text_font(detail_change, &lv_font_montserrat_14, 0);

  /* Owned position ("12.50 sh = $5916.25"); empty when no shares are set. */
  detail_holdings = lv_label_create(header);
  lv_label_set_text(detail_holdings, "");
  lv_obj_set_style_text_color(detail_holdings, lv_color_hex(0x8A98AD), 0);
  lv_obj_set_style_text_font(detail_holdings, &lv_font_montserrat_14, 0);

  /* Flex-grow spacer pushes the back button to the far right. */
  lv_obj_t *spacer = lv_obj_create(header);
  lv_obj_remove_style_all(spacer);
  lv_obj_set_height(spacer, 1);
  lv_obj_set_flex_grow(spacer, 1);

  lv_obj_t *back = create_text_button(header, LV_SYMBOL_LEFT, back_clicked,
                                      NULL);
  lv_obj_set_size(back, 44, DETAIL_HEADER_H - 8);
  lv_obj_set_ext_click_area(back, 8);

  /* Range buttons above the chart; index baked into the event user_data. */
  lv_obj_t *range_row = lv_obj_create(detail_screen);
  lv_obj_remove_style_all(range_row);
  lv_obj_set_size(range_row, DETAIL_CONTENT_W, DETAIL_BTN_ROW_H);
  lv_obj_align(range_row, LV_ALIGN_TOP_LEFT, 0, DETAIL_HEADER_H + 2);
  lv_obj_set_flex_flow(range_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(range_row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                        LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(range_row, LV_OBJ_FLAG_SCROLLABLE);

  const int button_w =
      (DETAIL_CONTENT_W - 4 * (DETAIL_NUM_RANGES - 1)) / DETAIL_NUM_RANGES;
  for (int i = 0; i < DETAIL_NUM_RANGES; ++i)
  {
    lv_obj_t *button = lv_button_create(range_row);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, button_w, DETAIL_BTN_ROW_H);
    lv_obj_set_style_radius(button, 5, 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(button, &lv_font_montserrat_14, 0);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, range_labels[i]);
    lv_obj_center(label);

    lv_obj_add_event_cb(button, range_clicked, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)i);
    detail_range_buttons[i] = button;
  }

  /* Card holding the chart, its Y-label gutter and X-label strip. */
  detail_card = lv_obj_create(detail_screen);
  lv_obj_set_size(detail_card, DETAIL_CONTENT_W, DETAIL_CARD_H);
  lv_obj_align(detail_card, LV_ALIGN_TOP_LEFT, 0, DETAIL_CARD_Y);
  lv_obj_set_style_bg_color(detail_card, lv_color_hex(0x121A25), 0);
  lv_obj_set_style_bg_opa(detail_card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(detail_card, lv_color_hex(0x263244), 0);
  lv_obj_set_style_border_width(detail_card, 1, 0);
  lv_obj_set_style_radius(detail_card, 10, 0);
  lv_obj_set_style_pad_all(detail_card, DETAIL_CARD_PAD, 0);
  lv_obj_clear_flag(detail_card, LV_OBJ_FLAG_SCROLLABLE);

  /* Chart fills the card initially; render_history() shrinks it so the
   * Y gutter (left) and X strip (below) sit outside its bounding box. */
  detail_chart = lv_chart_create(detail_card);
  lv_obj_set_size(detail_chart, DETAIL_CHART_W, DETAIL_CHART_H);
  lv_obj_set_pos(detail_chart, 0, 0);
  lv_chart_set_type(detail_chart, LV_CHART_TYPE_LINE);
  lv_chart_set_point_count(detail_chart, DETAIL_CR_MAX_OUT);
  lv_chart_set_div_line_count(detail_chart, 5, 0);
  lv_obj_set_style_pad_all(detail_chart, 0, LV_PART_MAIN);
  lv_obj_set_style_size(detail_chart, 0, 0, LV_PART_INDICATOR);
  lv_obj_set_style_line_width(detail_chart, 3, LV_PART_ITEMS);
  lv_obj_set_style_bg_opa(detail_chart, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(detail_chart, 0, 0);
  lv_obj_set_style_line_color(detail_chart, lv_color_hex(0x263244),
                              LV_PART_MAIN);
  lv_obj_set_style_line_opa(detail_chart, LV_OPA_40, LV_PART_MAIN);
  lv_obj_add_event_cb(detail_chart, chart_area_fill,
                      LV_EVENT_DRAW_MAIN_BEGIN, NULL);
  detail_series = lv_chart_add_series(detail_chart, detail_line_color,
                                      LV_CHART_AXIS_PRIMARY_Y);

  /* Round loading indicator, centered over the (blank) chart. */
  detail_spinner = lv_spinner_create(detail_card);
  lv_obj_set_size(detail_spinner, 48, 48);
  lv_obj_center(detail_spinner);
  lv_obj_set_style_arc_width(detail_spinner, 5, LV_PART_MAIN);
  lv_obj_set_style_arc_width(detail_spinner, 5, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(detail_spinner, lv_color_hex(0x263244),
                             LV_PART_MAIN);
  lv_obj_set_style_arc_color(detail_spinner, lv_color_hex(0xED1C24),
                             LV_PART_INDICATOR);

  detail_error_label = lv_label_create(detail_card);
  lv_label_set_text(detail_error_label, "no data");
  lv_obj_set_style_text_color(detail_error_label, lv_color_hex(0xF87171), 0);
  lv_obj_set_style_text_font(detail_error_label, &lv_font_montserrat_16, 0);
  lv_obj_center(detail_error_label);
  lv_obj_add_flag(detail_error_label, LV_OBJ_FLAG_HIDDEN);

  /* Tick label pools; render_history() formats, shows and places them. */
  for (int j = 0; j < DETAIL_MAX_Y_TICKS; ++j)
  {
    lv_obj_t *label = lv_label_create(detail_card);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_color(label, lv_color_hex(0x8A98AD), 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    detail_y_labels[j] = label;
  }
  for (int k = 0; k < DETAIL_X_TICKS; ++k)
  {
    lv_obj_t *label = lv_label_create(detail_card);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_color(label, lv_color_hex(0x8A98AD), 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    detail_x_labels[k] = label;
  }

  /* Current-price marker; chart child so chart-local coords apply. */
  detail_marker = lv_obj_create(detail_chart);
  lv_obj_remove_style_all(detail_marker);
  lv_obj_set_size(detail_marker, DETAIL_MARKER_SIZE, DETAIL_MARKER_SIZE);
  lv_obj_set_style_radius(detail_marker, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(detail_marker, LV_OPA_COVER, 0);
  lv_obj_clear_flag(detail_marker, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(detail_marker, LV_OBJ_FLAG_HIDDEN);

  apply_range_styles();
  update_detail();
  lv_screen_load(detail_screen);
  start_history_fetch();
}

void StartUiTask(void const *argument)
{
  (void)argument;

  printf("[ui] initializing LVGL\r\n");
  lv_init();
  lv_tick_set_cb(HAL_GetTick);
  printf("[ui] creating display\r\n");
  lv_display_t *display = lv_display_create(LCD_WIDTH, LCD_HEIGHT);
  lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
  /* Clear the second framebuffer so the first flip can't show garbage. */
  printf("[ui] clearing second framebuffer\r\n");
  memset(FRAMEBUFFER_1, 0, FRAMEBUFFER_SIZE);
  printf("[ui] configuring display buffers\r\n");
  lv_display_set_buffers(display, FRAMEBUFFER_0, FRAMEBUFFER_1,
                         FRAMEBUFFER_SIZE, LV_DISPLAY_RENDER_MODE_DIRECT);
  lv_display_set_flush_cb(display, display_flush);

  printf("[ui] creating market screen\r\n");
  create_market_screen();
  touch_ft5336_init();
  printf("[display] CYD-style markets list active\r\n");

  uint32_t last_update = 0;
  uint32_t seen_revision = 0;
  for (;;)
  {
    watchdog_checkin(WATCHDOG_UI);
    if (settings_generation() != settings_seen) rebuild_rows();
    if (HAL_GetTick() - last_update >= 500U)
    {
      uint32_t revision = stock_data_revision();
      if (rows_dirty || revision != seen_revision)
      {
        rows_dirty = false;
        seen_revision = revision;
        update_rows();
      }
      update_logos();
      update_status();
      update_detail();
      last_update = HAL_GetTick();
    }

    uint32_t delay_ms = lv_timer_handler();
    if (delay_ms < 5U) delay_ms = 5U;
    if (delay_ms > 20U) delay_ms = 20U;
    osDelay(delay_ms);
  }
}
