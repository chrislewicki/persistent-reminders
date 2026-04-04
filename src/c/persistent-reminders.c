#include <pebble.h>
#include <ctype.h>

// ============================================================
// Constants & types
// ============================================================

#define PERSIST_KEY_TEXT           0
#define PERSIST_KEY_WAKEUP_ID      1
#define PERSIST_KEY_STATE          2
#define PERSIST_KEY_PULSE_INTERVAL 3
#define PERSIST_KEY_TARGET_TIME    4
#define PERSIST_KEY_START_TIME     5

#define MAX_REMINDER_LENGTH        256

typedef enum {
  STATE_IDLE   = 0,
  STATE_ACTIVE = 1,
  STATE_ALARM  = 2
} AppState;

static const int32_t s_pulse_intervals[] = { 30, 60, 120, 300, 600, 900, 1800 };
static const char   *s_pulse_labels[]    = { "30s", "1m", "2m", "5m", "10m", "15m", "30m" };
#define NUM_INTERVALS ((int)ARRAY_LENGTH(s_pulse_intervals))

// ============================================================
// Global state
// ============================================================

static Window      *s_main_window;
static Window      *s_alarm_window;

static TextLayer   *s_title_layer;
static TextLayer   *s_status_layer;
static TextLayer   *s_interval_layer;

static TextLayer   *s_alarm_text_layer;
static TextLayer   *s_alarm_hint_layer;

static TextLayer   *s_hint_layer;

static Layer       *s_progress_layer;

static DictationSession *s_dictation_session;

static AppTimer    *s_initial_vibe_timer;
static AppTimer    *s_pulse_timer;
static AppTimer    *s_refresh_timer;

static AppState     s_app_state;
static char         s_reminder_text[MAX_REMINDER_LENGTH];
static int          s_interval_index;

// ============================================================
// Forward declarations
// ============================================================

static void prv_update_main_display(void);
static void prv_alarm_window_push(void);

// ============================================================
// Utilities
// ============================================================

static int prv_find_interval_index(int32_t seconds) {
  for (int i = 0; i < NUM_INTERVALS; i++) {
    if (s_pulse_intervals[i] == seconds) return i;
  }
  return 1; // default: 60s
}

// Returns a GRect inset from the window layer bounds.
// On round displays, adds margin so text isn't clipped by the bezel.
static GRect prv_usable_bounds(Layer *root) {
  GRect b = layer_get_bounds(root);
#ifdef PBL_ROUND
  return grect_inset(b, GEdgeInsets(20));
#else
  return b;
#endif
}

// ============================================================
// Time parsing
// ============================================================

static void prv_lowercase(char *dst, const char *src, size_t max) {
  size_t i;
  for (i = 0; src[i] && i < max - 1; i++) {
    dst[i] = (char)tolower((unsigned char)src[i]);
  }
  dst[i] = '\0';
}

// Reads consecutive ASCII digits from p. Stores result in *out.
// Returns count of digits consumed (0 if no digits found).
static int prv_parse_digits(const char *p, int *out) {
  int n = 0, count = 0;
  while (p[count] >= '0' && p[count] <= '9') {
    n = n * 10 + (p[count] - '0');
    count++;
  }
  *out = n;
  return count;
}

// Parses a written-out cardinal number (e.g., "fourteen", "forty-five", "twenty one").
// Returns number of characters consumed (0 if not recognized).
// Stores result in *out. Handles 1-99.
static int prv_parse_written_number(const char *p, int *out) {
  static const struct { const char *word; int val; } ones[] = {
    {"nineteen", 19}, {"eighteen", 18}, {"seventeen", 17}, {"sixteen", 16},
    {"fifteen", 15}, {"fourteen", 14}, {"thirteen", 13}, {"twelve", 12},
    {"eleven", 11}, {"ten", 10}, {"nine", 9}, {"eight", 8}, {"seven", 7},
    {"six", 6}, {"five", 5}, {"four", 4}, {"three", 3}, {"two", 2}, {"one", 1},
  };
  static const struct { const char *word; int val; } tens_words[] = {
    {"ninety", 90}, {"eighty", 80}, {"seventy", 70}, {"sixty", 60},
    {"fifty", 50}, {"forty", 40}, {"thirty", 30}, {"twenty", 20},
  };

  // Try tens (twenty through ninety), optionally followed by a ones word
  for (int i = 0; i < (int)(sizeof(tens_words) / sizeof(tens_words[0])); i++) {
    int tlen = (int)strlen(tens_words[i].word);
    if (strncmp(p, tens_words[i].word, tlen) != 0) continue;

    int total = tens_words[i].val;
    int consumed = tlen;

    // Optionally consume ones (1-9) after '-' or ' '
    if (p[consumed] == '-' || p[consumed] == ' ') {
      const char *q = p + consumed + 1;
      for (int j = (int)(sizeof(ones) / sizeof(ones[0])) - 1; j >= 0; j--) {
        if (ones[j].val >= 10) continue; // skip teens in compound
        int olen = (int)strlen(ones[j].word);
        if (strncmp(q, ones[j].word, olen) == 0 &&
            !isalpha((unsigned char)q[olen])) {
          total += ones[j].val;
          consumed += 1 + olen;
          break;
        }
      }
    }

    *out = total;
    return consumed;
  }

  // Try ones and teens (one through nineteen)
  for (int i = 0; i < (int)(sizeof(ones) / sizeof(ones[0])); i++) {
    int olen = (int)strlen(ones[i].word);
    if (strncmp(p, ones[i].word, olen) == 0 &&
        !isalpha((unsigned char)p[olen])) {
      *out = ones[i].val;
      return olen;
    }
  }

  return 0;
}

// Scans a lowercase string for the last " in <time>" phrase.
// On success: returns total seconds (>0) and sets *text_end to the
//   position in the string where " in ..." begins.
// On failure: returns 0.
static int prv_parse_time_phrase(const char *low, int *text_end) {
  int len = (int)strlen(low);
  int in_pos = -1;

  // Find the last " in " (leading space avoids matching mid-word substrings)
  for (int i = len - 4; i >= 0; i--) {
    if (strncmp(low + i, " in ", 4) == 0) {
      in_pos = i;
      break;
    }
  }
  if (in_pos < 0) return 0;

  const char *p = low + in_pos + 4; // points to text after " in "
  int hours = 0, mins = 0, secs = 0;

  if (strncmp(p, "half an hour", 12) == 0) {
    mins = 30;
  } else if (strncmp(p, "an hour", 7) == 0 || strncmp(p, "one hour", 8) == 0) {
    hours = 1;
  } else if (strncmp(p, "a minute", 8) == 0 || strncmp(p, "one minute", 10) == 0) {
    mins = 1;
  } else if (strncmp(p, "a few minutes", 13) == 0) {
    mins = 5;
  } else if (strncmp(p, "a second", 8) == 0 || strncmp(p, "one second", 10) == 0) {
    secs = 1;
  } else {
    // Try: <N> <unit> (numeric or written-out)
    int n, pos;
    pos = prv_parse_digits(p, &n);
    if (pos == 0) pos = prv_parse_written_number(p, &n);
    if (pos > 0 && n > 0 && p[pos] == ' ') {
      const char *unit = p + pos + 1;
      if (strncmp(unit, "second", 6) == 0) {
        secs = n;
      } else if (strncmp(unit, "minute", 6) == 0) {
        mins = n;
      } else if (strncmp(unit, "hour", 4) == 0) {
        hours = n;
        // Optionally parse additional minutes: "and M minutes" or "M minutes"
        const char *q = unit + 4;
        if (*q == 's') q++; // skip plural 's'
        if (*q == ' ') {
          q++;
          if (strncmp(q, "and ", 4) == 0) q += 4;
          int m, mpos;
          mpos = prv_parse_digits(q, &m);
          if (mpos == 0) mpos = prv_parse_written_number(q, &m);
          if (mpos > 0 && m > 0 && q[mpos] == ' ' &&
              strncmp(q + mpos + 1, "minute", 6) == 0) {
            mins = m;
          }
        }
      } else {
        return 0;
      }
    } else {
      return 0;
    }
  }

  int total = hours * 3600 + mins * 60 + secs;
  if (total <= 0) return 0;

  *text_end = in_pos;
  return total;
}

// Parses a voice transcription into reminder text and a duration in seconds.
// text_out receives the portion before " in <time>", with original casing.
// *seconds receives the parsed duration.
// Returns true on success.
static bool prv_parse_reminder(const char *transcription,
                                char *text_out, size_t text_max,
                                int *seconds) {
  char low[512];
  prv_lowercase(low, transcription, sizeof(low));

  int text_end = 0;
  int total = prv_parse_time_phrase(low, &text_end);
  if (total <= 0) return false;

  *seconds = total;

  // Trim trailing whitespace/punctuation from the text portion
  while (text_end > 0 &&
         (transcription[text_end - 1] == ' '  ||
          transcription[text_end - 1] == ','  ||
          transcription[text_end - 1] == '.')) {
    text_end--;
  }

  size_t copy_len = (size_t)text_end < text_max - 1 ? (size_t)text_end : text_max - 1;
  if (copy_len > 0) memcpy(text_out, transcription, copy_len);
  text_out[copy_len] = '\0';

  return true;
}

// ============================================================
// Vibration
// ============================================================

static void prv_pulse_callback(void *ctx);

// Three rapid pulses: clearly distinct from a single notification buzz.
static void prv_triple_pulse(void) {
  static const uint32_t segs[] = { 200, 100, 200, 100, 200 };
  VibePattern pat = { .durations = segs, .num_segments = ARRAY_LENGTH(segs) };
  vibes_enqueue_custom_pattern(pat);
}

static void prv_begin_pulse_sequence(void *ctx) {
  s_initial_vibe_timer = NULL;
  prv_triple_pulse();
  int32_t ms = s_pulse_intervals[s_interval_index] * 1000;
  s_pulse_timer = app_timer_register((uint32_t)ms, prv_pulse_callback, NULL);
}

static void prv_pulse_callback(void *ctx) {
  s_pulse_timer = NULL;
  prv_triple_pulse();
  int32_t ms = s_pulse_intervals[s_interval_index] * 1000;
  s_pulse_timer = app_timer_register((uint32_t)ms, prv_pulse_callback, NULL);
}

static void prv_stop_vibration(void) {
  if (s_pulse_timer)        { app_timer_cancel(s_pulse_timer);        s_pulse_timer = NULL; }
  if (s_initial_vibe_timer) { app_timer_cancel(s_initial_vibe_timer); s_initial_vibe_timer = NULL; }
  vibes_cancel();
}

static void prv_start_alarm_vibration(void) {
  // ~6 seconds of vibration: alternating long ON / short OFF segments
  static const uint32_t segs[] = { 2000, 200, 2000, 200, 2000 };
  VibePattern pat = { .durations = segs, .num_segments = ARRAY_LENGTH(segs) };
  vibes_enqueue_custom_pattern(pat);
  // After the initial pattern ends (~6s), start the recurring pulse
  s_initial_vibe_timer = app_timer_register(10500, prv_begin_pulse_sequence, NULL);
}

// ============================================================
// Persistent state
// ============================================================

static void prv_clear_alarm_state(void) {
  s_app_state = STATE_IDLE;
  s_reminder_text[0] = '\0';
  persist_write_int(PERSIST_KEY_STATE, STATE_IDLE);
  persist_delete(PERSIST_KEY_TEXT);
  persist_delete(PERSIST_KEY_WAKEUP_ID);
  persist_delete(PERSIST_KEY_TARGET_TIME);
  persist_delete(PERSIST_KEY_START_TIME);
}

static void prv_load_persisted(void) {
  s_interval_index = persist_exists(PERSIST_KEY_PULSE_INTERVAL)
      ? prv_find_interval_index(persist_read_int(PERSIST_KEY_PULSE_INTERVAL))
      : 1; // default: 60s

  s_app_state = persist_exists(PERSIST_KEY_STATE)
      ? (AppState)persist_read_int(PERSIST_KEY_STATE)
      : STATE_IDLE;

  if (persist_exists(PERSIST_KEY_TEXT)) {
    persist_read_string(PERSIST_KEY_TEXT, s_reminder_text, sizeof(s_reminder_text));
  } else {
    s_reminder_text[0] = '\0';
  }
}

// ============================================================
// Main window display
// ============================================================

// Draws the remaining-time progress bar. Fills black (empty) then white
// (remaining) shrinking from right to left as the deadline approaches.
static void prv_progress_update_proc(Layer *layer, GContext *ctx) {
  if (s_app_state != STATE_ACTIVE) return;  // transparent when not active

  GRect bounds = layer_get_bounds(layer);
  int32_t target = persist_read_int(PERSIST_KEY_TARGET_TIME);
  int32_t start  = persist_exists(PERSIST_KEY_START_TIME)
                   ? persist_read_int(PERSIST_KEY_START_TIME) : 0;
  int32_t now = (int32_t)time(NULL);
  int32_t total = (start > 0) ? (target - start) : 0;
  int32_t remaining = target - now;
  if (remaining < 0) remaining = 0;

  // Black background (empty portion)
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);

  // White fill shrinks from right as time passes
  if (total > 0) {
    int bar_w = (int)((int64_t)bounds.size.w * remaining / total);
    if (bar_w > 0) {
      graphics_context_set_fill_color(ctx, GColorWhite);
      graphics_fill_rect(ctx, GRect(0, 0, bar_w, bounds.size.h), 0, GCornerNone);
    }
  }
}

static void prv_update_main_display(void) {
  static char status_buf[320];
  static char interval_buf[32];

  snprintf(interval_buf, sizeof(interval_buf),
           "Pulse: %s\n(up/dn)", s_pulse_labels[s_interval_index]);
  text_layer_set_text(s_interval_layer, interval_buf);

  if (s_app_state == STATE_IDLE) {
    text_layer_set_font(s_status_layer,
                        fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
    text_layer_set_text(s_status_layer, "Hold SELECT\nto set a reminder.");
    text_layer_set_text(s_hint_layer, "");
  } else if (s_app_state == STATE_ACTIVE) {
    // Use a smaller font so reminder text + time fit on screen.
    text_layer_set_font(s_status_layer,
                        fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
    int32_t target = persist_read_int(PERSIST_KEY_TARGET_TIME);
    int remaining_s = (int)(target - time(NULL));
    if (remaining_s < 1) remaining_s = 1;
    int h = remaining_s / 3600;
    int m = (remaining_s % 3600) / 60;
    int s = remaining_s % 60;
    if (h > 0) {
      snprintf(status_buf, sizeof(status_buf),
               "%s\n%d:%02d:%02d remaining",
               s_reminder_text, h, m, s);
    } else {
      snprintf(status_buf, sizeof(status_buf),
               "%s\n%d:%02d remaining",
               s_reminder_text, m, s);
    }
    text_layer_set_text(s_status_layer, status_buf);
    text_layer_set_text(s_hint_layer, "Hold SELECT to cancel");
  }

  if (s_progress_layer) layer_mark_dirty(s_progress_layer);
}

static void prv_refresh_callback(void *ctx) {
  s_refresh_timer = NULL;
  if (s_app_state == STATE_ACTIVE) {
    prv_update_main_display();
    s_refresh_timer = app_timer_register(1000, prv_refresh_callback, NULL);
  }
}

// ============================================================
// Alarm window
// ============================================================

static void prv_dismiss_alarm(void) {
  prv_stop_vibration();
  prv_clear_alarm_state();
  window_stack_pop(true);
  // prv_main_window_appear fires after the pop and refreshes the main display
}

static void prv_alarm_any_button(ClickRecognizerRef r, void *ctx) {
  prv_dismiss_alarm();
}

static void prv_alarm_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_alarm_any_button);
  window_single_click_subscribe(BUTTON_ID_UP,     prv_alarm_any_button);
  window_single_click_subscribe(BUTTON_ID_DOWN,   prv_alarm_any_button);
  window_single_click_subscribe(BUTTON_ID_BACK,   prv_alarm_any_button);
}

static void prv_alarm_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect b = prv_usable_bounds(root);

  int hint_h = 44;
  int text_h = b.size.h - hint_h;

  s_alarm_text_layer = text_layer_create(
      GRect(b.origin.x, b.origin.y, b.size.w, text_h));
  text_layer_set_font(s_alarm_text_layer,
                      fonts_get_system_font(FONT_KEY_GOTHIC_28_BOLD));
  text_layer_set_text(s_alarm_text_layer, s_reminder_text);
  text_layer_set_text_alignment(s_alarm_text_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(s_alarm_text_layer, GTextOverflowModeWordWrap);
  text_layer_set_background_color(s_alarm_text_layer, GColorClear);
  text_layer_set_text_color(s_alarm_text_layer, GColorWhite);
  layer_add_child(root, text_layer_get_layer(s_alarm_text_layer));

  s_alarm_hint_layer = text_layer_create(
      GRect(b.origin.x, b.origin.y + text_h, b.size.w, hint_h));
  text_layer_set_font(s_alarm_hint_layer,
                      fonts_get_system_font(FONT_KEY_GOTHIC_18));
  text_layer_set_overflow_mode(s_alarm_hint_layer, GTextOverflowModeWordWrap);
  text_layer_set_text(s_alarm_hint_layer, "Press any button to dismiss");
  text_layer_set_text_alignment(s_alarm_hint_layer, GTextAlignmentCenter);
  text_layer_set_background_color(s_alarm_hint_layer, GColorClear);
  text_layer_set_text_color(s_alarm_hint_layer, GColorWhite);
  layer_add_child(root, text_layer_get_layer(s_alarm_hint_layer));

  prv_start_alarm_vibration();
}

static void prv_alarm_window_unload(Window *window) {
  text_layer_destroy(s_alarm_text_layer); s_alarm_text_layer = NULL;
  text_layer_destroy(s_alarm_hint_layer); s_alarm_hint_layer = NULL;
  window_destroy(s_alarm_window);
  s_alarm_window = NULL;
}

static void prv_alarm_window_push(void) {
  s_alarm_window = window_create();
  window_set_background_color(s_alarm_window, GColorBlack);
  window_set_click_config_provider(s_alarm_window, prv_alarm_click_config);
  window_set_window_handlers(s_alarm_window, (WindowHandlers){
    .load   = prv_alarm_window_load,
    .unload = prv_alarm_window_unload,
  });
  window_stack_push(s_alarm_window, true);
}

// ============================================================
// Dictation
// ============================================================

static void prv_dictation_callback(DictationSession *session,
                                    DictationSessionStatus status,
                                    char *transcription, void *ctx) {
  if (status == DictationSessionStatusSuccess) {
    char parsed_text[MAX_REMINDER_LENGTH];
    int seconds = 0;

    if (prv_parse_reminder(transcription, parsed_text, sizeof(parsed_text), &seconds)) {
      time_t target = time(NULL) + (time_t)seconds;
      WakeupId wakeup_id = wakeup_schedule(target, 0, true);

      if (wakeup_id >= 0) {
        strncpy(s_reminder_text, parsed_text, sizeof(s_reminder_text) - 1);
        s_reminder_text[sizeof(s_reminder_text) - 1] = '\0';
        s_app_state = STATE_ACTIVE;

        persist_write_string(PERSIST_KEY_TEXT,        s_reminder_text);
        persist_write_int(PERSIST_KEY_WAKEUP_ID,      (int32_t)wakeup_id);
        persist_write_int(PERSIST_KEY_STATE,          STATE_ACTIVE);
        persist_write_int(PERSIST_KEY_TARGET_TIME,    (int32_t)target);
        persist_write_int(PERSIST_KEY_START_TIME,     (int32_t)time(NULL));

        if (s_refresh_timer) app_timer_cancel(s_refresh_timer);
        s_refresh_timer = app_timer_register(1000, prv_refresh_callback, NULL);

        prv_update_main_display();
      } else {
        text_layer_set_text(s_status_layer,
            "Couldn't schedule\nreminder. Try again.");
      }
    } else {
      text_layer_set_text(s_status_layer,
          "Couldn't find a time.\nSay: \"...in 45 min\"");
    }
  } else if (status != DictationSessionStatusFailureTranscriptionRejected &&
             status != DictationSessionStatusFailureTranscriptionRejectedWithError) {
    // Show error for non-rejection failures only
    text_layer_set_text(s_status_layer,
        "Dictation failed.\nHold SELECT to retry.");
  }
  // User rejection: silently keep current state

  // Always destroy the session after each use; a fresh one is created on
  // the next SELECT press so a disconnected phone is automatically retried.
  dictation_session_destroy(session);
  s_dictation_session = NULL;
}

// ============================================================
// Wakeup service handler (alarm fires while app is already open)
// ============================================================

static void prv_wakeup_handler(WakeupId id, int32_t cookie) {
  s_app_state = STATE_ALARM;
  persist_write_int(PERSIST_KEY_STATE, STATE_ALARM);
  if (s_refresh_timer) {
    app_timer_cancel(s_refresh_timer);
    s_refresh_timer = NULL;
  }
  prv_alarm_window_push();
}

// ============================================================
// Main window button handlers
// ============================================================

// Creates a fresh dictation session and starts it.
// Called on long-press SELECT and on Quick Launch.
static void prv_start_dictation(void) {
  // Always create a fresh session so a previously disconnected phone is retried.
  if (s_dictation_session) {
    dictation_session_destroy(s_dictation_session);
    s_dictation_session = NULL;
  }
  s_dictation_session = dictation_session_create(
      MAX_REMINDER_LENGTH, prv_dictation_callback, NULL);
  if (s_dictation_session) {
    dictation_session_enable_confirmation(s_dictation_session, true);
    dictation_session_enable_error_dialogs(s_dictation_session, true);
    dictation_session_start(s_dictation_session);
  } else {
    text_layer_set_text(s_status_layer,
        "Connect Pebble app\nto phone, then\nhold SELECT again.");
  }
}

// Long-press SELECT: start dictation (IDLE) or cancel reminder (ACTIVE).
// Using long-press prevents the launcher's SELECT press from being delivered
// to the app as an accidental in-app click.
static void prv_select_long_press(ClickRecognizerRef r, void *ctx) {
  if (s_app_state == STATE_IDLE) {
    prv_start_dictation();
  } else if (s_app_state == STATE_ACTIVE) {
    WakeupId id = (WakeupId)persist_read_int(PERSIST_KEY_WAKEUP_ID);
    wakeup_cancel(id);
    if (s_refresh_timer) { app_timer_cancel(s_refresh_timer); s_refresh_timer = NULL; }
    prv_clear_alarm_state();
    prv_update_main_display();
  }
}

static void prv_up_click(ClickRecognizerRef r, void *ctx) {
  s_interval_index = (s_interval_index + 1) % NUM_INTERVALS;
  persist_write_int(PERSIST_KEY_PULSE_INTERVAL, s_pulse_intervals[s_interval_index]);
  prv_update_main_display();
}

static void prv_down_click(ClickRecognizerRef r, void *ctx) {
  s_interval_index = (s_interval_index - 1 + NUM_INTERVALS) % NUM_INTERVALS;
  persist_write_int(PERSIST_KEY_PULSE_INTERVAL, s_pulse_intervals[s_interval_index]);
  prv_update_main_display();
}

static void prv_main_click_config(void *ctx) {
  window_long_click_subscribe(BUTTON_ID_SELECT, 0, prv_select_long_press, NULL);
  window_single_click_subscribe(BUTTON_ID_UP,   prv_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_down_click);
}

// ============================================================
// Main window lifecycle
// ============================================================

static void prv_main_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect full = layer_get_bounds(root);  // physical screen bounds (no inset)
  GRect b = prv_usable_bounds(root);    // content-safe inset bounds

  // Title bar: top 28px — black background, white text.
  // Skipped on round watches: at the top edge of a circle the bezel clips
  // the layer horizontally, making the title unreadable.
#ifndef PBL_ROUND
  s_title_layer = text_layer_create(
      GRect(b.origin.x, b.origin.y, b.size.w, 28));
  text_layer_set_font(s_title_layer,
                      fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
  text_layer_set_text(s_title_layer, "Persistent Reminders");
  text_layer_set_text_alignment(s_title_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(s_title_layer, GTextOverflowModeWordWrap);
  text_layer_set_background_color(s_title_layer, GColorBlack);
  text_layer_set_text_color(s_title_layer, GColorWhite);
  layer_add_child(root, text_layer_get_layer(s_title_layer));
#endif

  // Layout constants
  int title_h        = PBL_IF_ROUND_ELSE(0, 28);
  int footer_h       = 44;
  int hint_h         = 20;
  int progress_bar_h = 8;
  int footer_y       = b.origin.y + b.size.h - footer_h;
  int progress_y     = footer_y - progress_bar_h;
  int hint_y         = progress_y - hint_h;

  // Status area: middle portion, white background / black text
  s_status_layer = text_layer_create(
      GRect(b.origin.x, b.origin.y + title_h,
            b.size.w, b.size.h - title_h - hint_h - progress_bar_h - footer_h));
  text_layer_set_font(s_status_layer,
                      fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(s_status_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(s_status_layer, GTextOverflowModeWordWrap);
  text_layer_set_background_color(s_status_layer, GColorClear);
  text_layer_set_text_color(s_status_layer, GColorBlack);
  layer_add_child(root, text_layer_get_layer(s_status_layer));

  // Hint area: small label just above the progress bar, shown when a reminder
  // is active so it doesn't compete with the reminder text and remaining time.
  s_hint_layer = text_layer_create(GRect(b.origin.x, hint_y, b.size.w, hint_h));
  text_layer_set_font(s_hint_layer, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  text_layer_set_text_alignment(s_hint_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(s_hint_layer, GTextOverflowModeWordWrap);
  text_layer_set_background_color(s_hint_layer, GColorClear);
  text_layer_set_text_color(s_hint_layer, GColorBlack);
  layer_add_child(root, text_layer_get_layer(s_hint_layer));

  // Interval footer: spans from the content footer start to the physical
  // screen bottom, at full screen width. Using full bounds (not the inset)
  // ensures the black background extends to the display edge on round watches.
  s_interval_layer = text_layer_create(
      GRect(full.origin.x, footer_y, full.size.w, full.size.h - footer_y));
  text_layer_set_font(s_interval_layer,
                      fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
  text_layer_set_text_alignment(s_interval_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(s_interval_layer, GTextOverflowModeWordWrap);
  text_layer_set_background_color(s_interval_layer, GColorBlack);
  text_layer_set_text_color(s_interval_layer, GColorWhite);
  layer_add_child(root, text_layer_get_layer(s_interval_layer));

  // Progress bar: sits immediately above the footer, full screen width.
  // The update proc draws a shrinking white bar on black showing time remaining.
  s_progress_layer = layer_create(
      GRect(full.origin.x, progress_y, full.size.w, progress_bar_h));
  layer_set_update_proc(s_progress_layer, prv_progress_update_proc);
  layer_add_child(root, s_progress_layer);

  prv_update_main_display();
}

static void prv_main_window_appear(Window *window) {
  // Called whenever this window becomes visible, including after the
  // alarm window is popped — ensures the display reflects current state
  prv_update_main_display();
}

static void prv_main_window_unload(Window *window) {
  if (s_title_layer) { text_layer_destroy(s_title_layer); s_title_layer = NULL; }
  text_layer_destroy(s_status_layer);
  text_layer_destroy(s_hint_layer);
  text_layer_destroy(s_interval_layer);
  layer_destroy(s_progress_layer); s_progress_layer = NULL;
}

// ============================================================
// App init / deinit
// ============================================================

static void prv_init(void) {
  prv_load_persisted();

  // Subscribe to wakeup events for the case where the alarm fires while
  // the app is already open
  wakeup_service_subscribe(prv_wakeup_handler);

  // Push main window (always present as the base of the stack).
  // Use animated=false when a wakeup fired this launch so the alarm window
  // can animate in without conflicting with a simultaneous main-window push.
  s_main_window = window_create();
  window_set_background_color(s_main_window, GColorWhite);
  window_set_click_config_provider(s_main_window, prv_main_click_config);
  window_set_window_handlers(s_main_window, (WindowHandlers){
    .load   = prv_main_window_load,
    .appear = prv_main_window_appear,
    .unload = prv_main_window_unload,
  });

  if (launch_reason() == APP_LAUNCH_WAKEUP) {
    // Wakeup fired — push main window silently, then alarm window on top
    WakeupId id;
    int32_t  cookie;
    wakeup_get_launch_event(&id, &cookie);
    s_app_state = STATE_ALARM;
    persist_write_int(PERSIST_KEY_STATE, STATE_ALARM);
    window_stack_push(s_main_window, false);
    prv_alarm_window_push();
  } else {
    window_stack_push(s_main_window, true);
    // Normal launch
    if (s_app_state == STATE_ALARM) {
      // Guard against stale ALARM state (e.g. app was killed mid-alarm)
      prv_clear_alarm_state();
    }
    if (s_app_state == STATE_ACTIVE) {
      // Start countdown refresh while app is visible
      s_refresh_timer = app_timer_register(1000, prv_refresh_callback, NULL);
    }
    // Quick Launch: skip the "Hold SELECT" screen and go straight to dictation.
    // window_stack_push loads the window synchronously, so layers are ready.
    if (launch_reason() == APP_LAUNCH_QUICK_LAUNCH && s_app_state == STATE_IDLE) {
      prv_start_dictation();
    }
  }
}

static void prv_deinit(void) {
  if (s_refresh_timer) { app_timer_cancel(s_refresh_timer); s_refresh_timer = NULL; }
  prv_stop_vibration();
  persist_write_int(PERSIST_KEY_PULSE_INTERVAL, s_pulse_intervals[s_interval_index]);
  if (s_dictation_session) {
    dictation_session_destroy(s_dictation_session);
    s_dictation_session = NULL;
  }
  // s_alarm_window is self-destroyed in its own unload handler
  window_destroy(s_main_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
