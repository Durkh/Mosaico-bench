// SPDX-License-Identifier: Apache-2.0
#include "app_panel.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_panel_qr.h"
#include "app_text.h"
#define GSP_BUNDLE_ENABLE_RAW_IDS 1 /* The tables below address elements by bind. */
#include "bundle_gsp.h"

#define TICK_MS          50
#define STATUS_TICKS     (500 / TICK_MS)
#define ALERT_TICKS      (2000 / TICK_MS)
/* A settings change usually takes 2.5 s at most, and may wait for one before it. */
#define REQUEST_TICKS    (5000 / TICK_MS)
#define NET_GUARD_TICKS  (1000 / TICK_MS) /* Longer than between the taps of a double tap. */
#define ENTRIES_PER_TICK 128 /* 921600 baud brings 72, of 64 bytes each. */
#define FLUSH_TIMEOUT_MS 1000

/* Too far behind, the view jumps to a remembered entry near the newest one. */
#define SKIP_BEHIND  (256u * 1024u)
#define SKIP_KEEP    (8u * 1024u) /* Kept before the newest entry: well over one screen. */
#define MARK_SPACING (4u * 1024u)
#define MARKS        4

#define ROWS       14
#define COLS       41
#define TEXT_SIZE  64
#define BLOCK_CHAR "\xe2\x96\x88" /* U+2588, the cursor. */

#define QR_TEXT_SIZE 256

#define KEY_ENTER  0x0D
#define KEY_CTRL_C 0x03

#define BAUD_KEYS  9  /* The baud buttons the settings sheet offers. */
#define RUN_SLOTS  4  /* Running-tool rows; UART always runs and is never listed. */
#define CELLS_COUNT 40 /* Wiring-table cells: H1 P1..P20 then H2 P1..P20. */

#define I2C_HIT_ROWS   8  /* Scan-result rows the scene shows; the snapshot keeps 16. */
#define I2C_REG_DIGITS 2  /* The register field takes two hex digits. */
#define I2C_DATA_MAX   16 /* Bytes the comm sheet's data field holds. */
#define I2C_LEN_MAX    16 /* Bytes the Read ops ask for at most. */
#define I2C_OUT_SHOW   12 /* Bytes the OUT label shows in full; past that, "...". */
#define I2C_OUT_SIZE   48 /* Room for I2C_OUT_SHOW bytes, their spaces and " ...". */

#define SIG_DUTY_STEP_MILLIPCT 5000 /* The D-/D+ keys step duty by 5 %. */

#define SPI_ADDR_DIGITS 6 /* The address field takes six hex digits: the 24-bit space. */
#define SPI_DATA_MAX    16 /* Bytes the op sheet's data field holds for a program. */
#define SPI_LEN_MAX     64 /* Bytes the Read ops ask for at most. */
#define SPI_OUT_SIZE    48 /* Room for the shared renderer's 12 shown bytes, their
                            * spaces and " ...", as in the I2C OUT label. */

#define NO_BIND       0xFFFFu    /* A slot the current scene does not have. */
#define COLOR_UNKNOWN 0xFFFFFFFFu /* A cell color not sent yet. */

/* Wiring-table colors, pre-converted to the profile's native RGB565 (R13a). GSP has no
 * dashed border, so a power pin is approximated by the dim color; see the README. */
#define COLOR_ACCENT 0xFBC7u /* #FF7A3D, a running tool holds the pin. */
#define COLOR_HELD   0xF649u /* #F2C94C, held by another tool: the degraded notice. */
#define COLOR_IDLE   0xA513u /* #A5A198, an instrument pin, its tool not running. */
#define COLOR_DIM    0x2103u /* #23221F, unused, codec-muxed or a power pin. */

/* The tool name the run rows and the "owned by" notice show, in upper case. */
typedef enum {
    TEXT_ROW_FIRST,
    TEXT_NOTE = TEXT_ROW_FIRST + ROWS,
    TEXT_ALERT,
    TEXT_SERIAL_TITLE,
    TEXT_SERIAL_NOTE,
    TEXT_SERIAL_ALERT,
    TEXT_STRIP_LABEL,
    TEXT_RATE,
    TEXT_NET_TITLE,
    TEXT_NET_NOTE,
    TEXT_NET_NAME,
    TEXT_NET_LINE_0,
    TEXT_NET_LINE_1,
    TEXT_NET_LINE_2,
    TEXT_NET_HEADING,
    TEXT_NET_CAPTION_0,
    TEXT_NET_VALUE_0,
    TEXT_NET_ADDRESS_LONG,
    TEXT_NET_CAPTION_1,
    TEXT_NET_PASSWORD,
    TEXT_NET_PIN,
    TEXT_STEP,
    TEXT_QR_NOTE,
    TEXT_SUITE_INFO,
    TEXT_I2C_HIT_FIRST, /* The eight scan-result rows: TEXT_I2C_HIT_FIRST + 0..7. */
    TEXT_I2C_NOTE = TEXT_I2C_HIT_FIRST + I2C_HIT_ROWS,
    TEXT_I2C_ALERT,
    TEXT_I2C_COMM_TITLE,
    TEXT_I2C_REG,
    TEXT_I2C_WIDTH,
    TEXT_I2C_DATA,
    TEXT_I2C_OUT,
    TEXT_I2C_LEN,
    TEXT_SPI_ID,         /* The JEDEC ID readout. */
    TEXT_SPI_STATE,      /* The bus state line: down, up, and the wiring warning. */
    TEXT_SPI_RESULT,     /* The last op's result line. */
    TEXT_SPI_NOTE,
    TEXT_SPI_ALERT,
    TEXT_SPI_OP_TITLE,   /* The op sheet's title: READ, WRITE or ERASE. */
    TEXT_SPI_ADDR,
    TEXT_SPI_DATA,
    TEXT_SPI_OUT,
    TEXT_SPI_LEN,
    TEXT_ADC_CH_FIRST,   /* The four channel rows: TEXT_ADC_CH_FIRST + 0..3. */
    TEXT_ADC_STATE = TEXT_ADC_CH_FIRST + APP_ADC_CHANNEL_COUNT, /* The gap the rows take. */
    /* The tool's state line: stopped, or sampling with rate and mode. */
    TEXT_ADC_CAPTURE,    /* The capture state line; empty while no capture has run. */
    TEXT_ADC_CAPTURE_KEY,/* The Capture soft key's label: "Capture", or "Stop" while armed. */
    TEXT_ADC_NOTE,
    TEXT_ADC_ALERT,
    TEXT_PWM_ROW_PWM,      /* The three mode rows: PWM, FREQ and RMT. */
    TEXT_PWM_ROW_FREQ,
    TEXT_PWM_ROW_RMT,
    TEXT_PWM_STATE,        /* The tool's state line: stopped, or what is running. */
    TEXT_PWM_PATTERN,      /* The pattern summary line. */
    TEXT_PWM_NOTE,
    TEXT_PWM_ALERT,
    TEXT_RUN_FIRST,
    TEXT_COUNT = TEXT_RUN_FIRST + RUN_SLOTS
} text_id_t;

typedef enum {
    MARK_PAUSED,
    MARK_SETTINGS_SHEET,
    MARK_DATA_7,
    MARK_DATA_8,
    MARK_PARITY_NONE,
    MARK_PARITY_EVEN,
    MARK_PARITY_ODD,
    MARK_STOP_BITS_1,
    MARK_STOP_BITS_2,
    MARK_BAUD_FIRST,
    MARK_NET_DETAILS = MARK_BAUD_FIRST + BAUD_KEYS,
    MARK_NET_MESSAGE,
    MARK_NET_RETRY,
    MARK_NET_USE_OWN,
    MARK_NET_STEP,
    MARK_QR_BOX,
    /* The I2C and SPI scenes' marks; they stay before the run/stop slots, whose
     * indices are formulas from MARK_RUN_STOP_FIRST. */
    MARK_I2C_SETTINGS_SHEET,
    MARK_I2C_COMM_SHEET,
    MARK_I2C_RUNMK,
    MARK_I2C_SCAN_LAMP,
    MARK_I2C_ON_RATE_100K,
    MARK_I2C_ON_RATE_400K,
    MARK_SPI_SETTINGS_SHEET,
    MARK_SPI_OP_SHEET,
    MARK_SPI_RUNMK,
    MARK_SPI_ON_CLOCK_100K,
    MARK_SPI_ON_CLOCK_1M,
    MARK_SPI_ON_CLOCK_10M,
    MARK_SPI_ON_CLOCK_40M,
    MARK_ADC_SETTINGS_SHEET,
    MARK_ADC_RUNMK,
    MARK_ADC_ON_RATE_1,
    MARK_ADC_ON_RATE_10,
    MARK_ADC_ON_RATE_50,
    MARK_ADC_ON_RATE_200,
    MARK_ADC_ON_AVG_1,
    MARK_ADC_ON_AVG_4,
    MARK_ADC_ON_AVG_16,
    MARK_ADC_ON_AVG_64,
    MARK_ADC_ON_CH_2,
    MARK_ADC_ON_CH_3,
    MARK_PWM_SETTINGS_SHEET,
    MARK_PWM_RUNMK,
    MARK_PWM_ON_FREQ_1K,
    MARK_PWM_ON_FREQ_10K,
    MARK_PWM_ON_FREQ_100K,
    MARK_PWM_ON_DUTY_0,
    MARK_PWM_ON_DUTY_25,
    MARK_PWM_ON_DUTY_50,
    MARK_PWM_ON_DUTY_75,
    MARK_PWM_ON_DUTY_100,
    MARK_RUN_STOP_FIRST,
    /* After the run/stop slots, whose indices are MARK_RUN_STOP_FIRST + 0..RUN_SLOTS-1. */
    MARK_STRIP = MARK_RUN_STOP_FIRST + RUN_SLOTS,    /* Hidden in APP_CHROME_KEYS. */
    MARK_SOFTKEYS = MARK_RUN_STOP_FIRST + RUN_SLOTS + 1, /* Hidden in APP_CHROME_STRIP. */
    MARK_COUNT = MARK_RUN_STOP_FIRST + RUN_SLOTS + 2
} mark_id_t;

#include "bundle_binds.inc" /* Per-scene text and mark binds; NO_BIND where a scene lacks one. */

/* Baud values, in the order MARK_BAUD_FIRST counts them. */
static const uint32_t BAUD_VALUES[BAUD_KEYS] = {
    9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1500000,
};

#include "bundle_cells.inc" /* The authored wiring-table cells, in bundle order. */

/* GPIOs an instrument tool can hold, the union of the arbiter's maps in app_pins.c. A pin
 * outside this set is unused or codec-muxed and stays dim. Kept in step with app_pins.c by
 * hand: it does not expose its maps. */
static const int16_t INSTRUMENT_GPIOS[] = { 0, 1, 10, 11, 19, 38, 46, 47, 48, 53, 55 };

/* ADC's optional pins: held while free, "owned by" another tool once taken (spec section 15). */
static const int16_t ADC_OPTIONAL_GPIOS[] = { 48, 53 };

/* The logical channels' GPIOs, in channel order; the rows and the wiring help name them. */
static const int16_t ADC_GPIOS[APP_ADC_CHANNEL_COUNT] = { 46, 47, 48, 53 };

/* The tools a stop button can name, in tool-enum order; UART always runs and is never
 * stoppable, so it is left out. Run row N and stop button N both address this slot. */
static const app_pin_tool_t STOPPABLE[RUN_SLOTS] = {
    APP_PIN_TOOL_I2C, APP_PIN_TOOL_SPI, APP_PIN_TOOL_ADC, APP_PIN_TOOL_PWM,
};

typedef enum { SHOWN_UNKNOWN, SHOWN_NO, SHOWN_YES } shown_t;

/* What one label should show and what GSP last accepted for it. */
typedef struct {
    char wanted[TEXT_SIZE];
    char shown[TEXT_SIZE];
    bool known; /* shown is valid. */
} text_slot_t;

/* What one wiring cell should show: its fill color and its function label. */
typedef struct {
    uint32_t color;      /* RGB565; COLOR_UNKNOWN until the first send. */
    char fn[TEXT_SIZE];  /* The label last sent, authored or an "owned by" notice. */
    bool fn_known;
} cell_slot_t;

typedef struct {
    const char *text; /* A literal, or NULL. */
    const char *next; /* Shown after a loss alert, which it must not replace. */
    uint8_t ticks;
    bool loss;        /* Tells that output is missing. */
} alert_t;

typedef enum {
    QR_IDLE,    /* No image was submitted for qr_text. */
    QR_BUSY,    /* GSP is decoding it. */
    QR_READY,
    QR_FAILED,
} qr_state_t;

enum {
    SETTING_BAUD = 1 << 0,
    SETTING_DATA_BITS = 1 << 1,
    SETTING_PARITY = 1 << 2,
    SETTING_STOP_BITS = 1 << 3,
};

/* The comm sheet's keypad edits the focused field. */
enum { I2C_FOCUS_REG = 0, I2C_FOCUS_DATA = 1, I2C_FOCUS_NONE = 2 };

/* The op sheet's keypad edits the focused field, the same way. */
enum { SPI_FOCUS_ADDR = 0, SPI_FOCUS_DATA = 1, SPI_FOCUS_NONE = 2 };

/* What the op sheet's Run key does; the soft keys that open it choose. */
enum { SPI_OP_READ = 0, SPI_OP_WRITE = 1, SPI_OP_ERASE = 2 };

/* The post-button ring's capacity: a power of two, and more than a hand can press
 * between two UI ticks, so a full ring means the UI loop has stalled, not that the
 * button was pressed too fast. */
enum { BUTTON_SLOTS = 4 };

struct app_panel {
    esp_gsp_handle_t ui;
    app_panel_ports_t ports;
    void *timer;

    int scene; /* app_panel_scene_t; the bundle's current scene. */
    text_slot_t texts[TEXT_COUNT];
    bool wanted[MARK_COUNT];
    shown_t shown[MARK_COUNT];
    cell_slot_t cells[CELLS_COUNT];
    alert_t output_alert, serial_alert;

    app_text_handle_t text;
    uint64_t cursor;
    uint64_t marks[MARKS]; /* Entry positions seen as the newest one, oldest first. */
    uint8_t mark_count;
    bool paused;
    app_record_entry_t entry;
    uint8_t payload[APP_RECORD_MAX_PAYLOAD + 1]; /* One more to end an event's text. */

    app_panel_status_t status;
    uint8_t status_ticks;           /* Until the next refresh. */
    app_uart_settings_t requested;  /* Valid for the settings in pending. */
    uint8_t pending;                /* SETTING_* asked for here and not yet seen in force. */
    uint8_t request_ticks;          /* Until they are given up. */

    app_net_state_t net_state;
    uint8_t net_guard_ticks;        /* Until a network button works again. */
    bool page_step;                 /* Own network: showing step 2. */
    char qr_wanted[QR_TEXT_SIZE];   /* May hold a password; empty while no code is wanted. */
    char qr_text[QR_TEXT_SIZE];     /* What qr_state is about; empty for the blank image. */
    bool gsp_has_code;              /* GSP may still hold an image that is not blank. */
    atomic_int qr_state;            /* qr_state_t; completion may come from another task. */
    uint8_t modules[APP_PANEL_QR_MAX_MODULES * APP_PANEL_QR_MAX_MODULES];

    /* The I2C scene: the comm sheet's editing state and the scan's outcome. */
    alert_t i2c_alert;
    uint8_t i2c_addr;                   /* The tapped target; 0 until one is chosen. */
    uint8_t i2c_focus;                  /* I2C_FOCUS_*: which field the keypad edits. */
    uint8_t i2c_width;                  /* 8 or 16, the register width. */
    uint8_t i2c_len;                    /* Bytes the Read ops ask for, 1..I2C_LEN_MAX. */
    char i2c_reg[I2C_REG_DIGITS + 1];   /* The register field's hex digits. */
    char i2c_data[I2C_DATA_MAX * 2 + 1]; /* The data field's hex digits. */
    char i2c_out[I2C_OUT_SIZE];         /* The last transfer's result, as shown. */
    char i2c_scan_note[TEXT_SIZE];      /* The latest scan's outcome line. */
    char i2c_alert_text[TEXT_SIZE];     /* The transfer alert's text; alerts keep pointers. */
    bool i2c_scan_pending;              /* A scan was queued; its outcome is not in yet. */

    /* The SPI scene: the op sheet's editing state and the last result. */
    alert_t spi_alert;
    uint8_t spi_mode;                  /* SPI_OP_*: what the op sheet's Run key does. */
    uint8_t spi_focus;                 /* SPI_FOCUS_*: which field the keypad edits. */
    uint8_t spi_len;                   /* Bytes the Read/Write ops ask for, 1..SPI_LEN_MAX. */
    char spi_addr[SPI_ADDR_DIGITS + 1]; /* The address field's hex digits. */
    char spi_data[SPI_DATA_MAX * 2 + 1]; /* The data field's hex digits. */
    char spi_out[SPI_OUT_SIZE];        /* The op sheet's last result, as shown. */
    char spi_result[TEXT_SIZE];        /* The main view's last result line. */
    char spi_alert_text[TEXT_SIZE];    /* An op alert's text; alerts keep pointers. */
    bool spi_chip_armed;               /* Erase-chip's first tap; the second one runs it. */
    bool spi_erase_pending;            /* A chip erase is queued; its result is not in the snapshot yet. */

    /* The ADC scene has no editing state; a failed key press waits to be seen,
     * as the other scenes' do. */
    alert_t adc_alert;

    /* The signal scene has no editing state either: the mode rows and the soft
     * keys act on the snapshot directly. */
    alert_t signal_alert;

    app_chrome_state_t chrome;      /* The AI button's chrome state; the UI loop owns it. */
    /* Button events posted from the button task and drained by the UI loop's tick:
     * one producer, one consumer; a slot holds event + 1, zero means empty. */
    atomic_uint button_write;
    atomic_uint button_read;        /* Only the UI loop advances it. */
    atomic_int button_slots[BUTTON_SLOTS];
};

/* Volatile, so that clearing memory that is not read again is not left out. */
static void wipe(void *data, size_t len)
{
    volatile uint8_t *bytes = data;
    while (len-- > 0) {
        *bytes++ = 0;
    }
}

/* ---- Showing: callers set what they want; sync_ui() sends the differences. ---- */

/* The fonts hold ASCII only: other characters show as '?'. */
static void want_text(struct app_panel *panel, text_id_t id, const char *text)
{
    char *out = panel->texts[id].wanted;
    size_t len = 0;
    for (; *text != '\0' && len < TEXT_SIZE - 1; text++) {
        const uint8_t byte = (uint8_t) * text;
        if ((byte & 0xC0) != 0x80) { /* Not a UTF-8 continuation byte. */
            out[len++] = byte >= 0x20 && byte <= 0x7E ? (char)byte : '?';
        }
    }
    memset(out + len, 0, TEXT_SIZE - len); /* Leaves nothing of a longer password. */
}

/* A failed update, such as a full command queue, is repeated on the next tick. Bind ids are
 * scene-local, so the tables switch with the scene; a slot the scene lacks is left alone. */
static void sync_ui(struct app_panel *panel)
{
    const uint16_t *text_binds;
    const uint16_t *mark_binds;
    if (panel->scene == APP_PANEL_SCENE_UART) {
        text_binds = UART_TEXT_BINDS;
        mark_binds = UART_MARK_BINDS;
    } else if (panel->scene == APP_PANEL_SCENE_I2C) {
        text_binds = I2C_TEXT_BINDS;
        mark_binds = I2C_MARK_BINDS;
    } else if (panel->scene == APP_PANEL_SCENE_SPI) {
        text_binds = SPI_TEXT_BINDS;
        mark_binds = SPI_MARK_BINDS;
    } else if (panel->scene == APP_PANEL_SCENE_ADC) {
        text_binds = ADC_TEXT_BINDS;
        mark_binds = ADC_MARK_BINDS;
    } else if (panel->scene == APP_PANEL_SCENE_PWM) {
        text_binds = PWM_TEXT_BINDS;
        mark_binds = PWM_MARK_BINDS;
    } else {
        text_binds = SYSTEM_TEXT_BINDS;
        mark_binds = SYSTEM_MARK_BINDS;
    }
    for (size_t i = 0; i < TEXT_COUNT; i++) {
        text_slot_t *slot = &panel->texts[i];
        const uint16_t bind = text_binds[i];
        if (bind == NO_BIND) {
            continue;
        }
        if ((!slot->known || strcmp(slot->wanted, slot->shown) != 0) &&
                esp_gsp_set_text(panel->ui, bind, slot->wanted) == ESP_GSP_OK) {
            memcpy(slot->shown, slot->wanted, sizeof(slot->shown));
            slot->known = true;
        }
    }
    for (size_t i = 0; i < MARK_COUNT; i++) {
        const uint16_t bind = mark_binds[i];
        if (bind == NO_BIND) {
            continue;
        }
        const shown_t wanted = panel->wanted[i] ? SHOWN_YES : SHOWN_NO;
        if (panel->shown[i] != wanted &&
                esp_gsp_set_visible(panel->ui, bind, panel->wanted[i]) == ESP_GSP_OK) {
            panel->shown[i] = wanted;
        }
    }
}

static void raise_alert(alert_t *alert, const char *text)
{
    if (alert->text && alert->loss) {
        alert->next = text;
        return;
    }
    alert->text = text;
    alert->ticks = ALERT_TICKS;
}

static void raise_loss(alert_t *alert, const char *text)
{
    if (alert->text && !alert->loss) {
        alert->next = alert->text;
    }
    alert->text = text;
    alert->ticks = ALERT_TICKS;
    alert->loss = true;
}

static void age_alert(alert_t *alert)
{
    if (alert->ticks > 0 && --alert->ticks == 0) {
        alert->text = alert->next;
        alert->next = NULL;
        alert->loss = false;
        alert->ticks = alert->text ? ALERT_TICKS : 0;
    }
}

/* Unlike a loss, a failed key press is no news when the view is opened again. */
static void drop_key_alerts(alert_t *alert)
{
    alert->next = NULL;
    if (!alert->loss) {
        alert->text = NULL;
        alert->ticks = 0;
    }
}

/* An alert takes the place of the line below the title. */
static void want_note(struct app_panel *panel, text_id_t note_id, text_id_t alert_id,
                      const alert_t *alert, const char *note)
{
    want_text(panel, note_id, alert->text ? "" : note);
    want_text(panel, alert_id, alert->text ? alert->text : "");
}

/* ---- Output ---- */

/* The newest position always starts an entry, so it can be read from later. */
static void remember_position(struct app_panel *panel)
{
    const uint64_t head = app_record_stats(panel->ports.record).head;
    if (panel->mark_count > 0 && head - panel->marks[panel->mark_count - 1] < MARK_SPACING) {
        return;
    }
    if (panel->mark_count == MARKS) {
        memmove(panel->marks, panel->marks + 1, (MARKS - 1) * sizeof(panel->marks[0]));
        panel->mark_count--;
    }
    panel->marks[panel->mark_count++] = head;
}

static void skip_if_far_behind(struct app_panel *panel)
{
    const uint64_t head = app_record_stats(panel->ports.record).head;
    if (head - panel->cursor <= SKIP_BEHIND) {
        return;
    }
    for (size_t i = panel->mark_count; i-- > 0;) {
        const uint64_t mark = panel->marks[i];
        if (mark > panel->cursor && head - mark >= SKIP_KEEP) {
            panel->cursor = mark;
            app_text_clear(panel->text); /* What it shows does not continue here. */
            app_text_notice(panel->text, "skipped to recent output");
            raise_loss(&panel->output_alert, "Skipped to recent output");
            return;
        }
    }
}

static void show_entry(struct app_panel *panel)
{
    const app_record_entry_t *entry = &panel->entry;
    if (entry->flags & APP_RECORD_FLAG_CLEARED) {
        app_text_clear(panel->text);
    }
    if (entry->flags & APP_RECORD_FLAG_GAP) {
        app_text_notice(panel->text, "earlier output was dropped");
        raise_loss(&panel->output_alert, "Earlier output was dropped");
    }
    if (entry->kind == APP_RECORD_KIND_EVENT) {
        panel->payload[entry->len] = '\0';
        app_text_notice(panel->text, (const char *)panel->payload);
    } else {
        app_text_feed(panel->text, panel->payload, entry->len);
    }
}

static void read_record(struct app_panel *panel)
{
    app_record_handle_t record = panel->ports.record;
    skip_if_far_behind(panel);
    for (int i = 0; i < ENTRIES_PER_TICK; i++) {
        if (app_record_read(record, panel->cursor, &panel->entry, panel->payload,
                            APP_RECORD_MAX_PAYLOAD) != ESP_OK) {
            /* A clear with nothing after it has no entry to report it. */
            const app_record_stats_t stats = app_record_stats(record);
            if (stats.tail == stats.head && panel->cursor < stats.head) {
                app_text_clear(panel->text);
                panel->cursor = stats.head;
            }
            return;
        }
        show_entry(panel);
        panel->cursor = panel->entry.next;
    }
}

static void want_rows(struct app_panel *panel)
{
    uint16_t cursor_row;
    uint16_t cursor_col;
    app_text_cursor(panel->text, &cursor_row, &cursor_col);
    for (uint16_t row = 0; row < ROWS; row++) {
        char *out = panel->texts[TEXT_ROW_FIRST + row].wanted;
        const char *text = app_text_row(panel->text, row);
        if (row == cursor_row && cursor_col < COLS) {
            /* The block replaces the character under the cursor, if there is one. */
            const char *rest = strlen(text) > cursor_col ? text + cursor_col + 1 : "";
            snprintf(out, TEXT_SIZE, "%-*.*s" BLOCK_CHAR "%s", cursor_col, cursor_col, text, rest);
        } else {
            snprintf(out, TEXT_SIZE, "%s", text);
        }
    }
}

static void send_key(struct app_panel *panel, uint8_t key)
{
    if (panel->ports.send(panel->ports.ctx, &key, 1) != ESP_OK) {
        raise_alert(&panel->output_alert, "Busy: not sent");
    }
}

/* ---- Status ---- */

/* Three significant digits or more, such as "48.2 KB"; 1 KB is 1000 bytes. */
static void format_note(struct app_panel *panel, char *out, size_t cap)
{
    static const char *const units[] = { "KB", "MB", "GB", "TB" };
    const uint64_t bytes = panel->status.rx_bytes;
    int used;
    if (bytes < 1000) {
        used = snprintf(out, cap, "%u B received, ", (unsigned)bytes);
    } else {
        size_t unit = 0;
        uint64_t tenths = bytes / 100;
        while (tenths >= 10000 && unit + 1 < sizeof(units) / sizeof(units[0])) {
            tenths /= 1000;
            unit++;
        }
        used = snprintf(out, cap, "%" PRIu64 ".%u %s received, ", tenths / 10,
                        (unsigned)(tenths % 10), units[unit]);
    }
    const uint32_t losses = panel->status.overruns;
    if (losses == 0) {
        snprintf(out + used, cap - (size_t)used, "no data lost");
    } else {
        snprintf(out + used, cap - (size_t)used, "data lost %" PRIu32 " time%s", losses,
                 losses == 1 ? "" : "s");
    }
}

static void want_uart(struct app_panel *panel)
{
    const app_uart_settings_t *uart = &panel->status.uart;
    char title[APP_UART_SETTINGS_TEXT_SIZE] = "";
    if (app_uart_settings_valid(uart)) {
        app_uart_settings_format(uart, title);
    }
    want_text(panel, TEXT_SERIAL_TITLE, title);
    for (size_t i = 0; i < BAUD_KEYS; i++) {
        panel->wanted[MARK_BAUD_FIRST + i] = uart->baud == BAUD_VALUES[i];
    }
    panel->wanted[MARK_DATA_7] = uart->data_bits == 7;
    panel->wanted[MARK_DATA_8] = uart->data_bits == 8;
    panel->wanted[MARK_PARITY_NONE] = uart->parity == 'N';
    panel->wanted[MARK_PARITY_EVEN] = uart->parity == 'E';
    panel->wanted[MARK_PARITY_ODD] = uart->parity == 'O';
    panel->wanted[MARK_STOP_BITS_1] = uart->stop_bits == 1;
    panel->wanted[MARK_STOP_BITS_2] = uart->stop_bits == 2;
}

/* ---- Wiring table helpers ---- */

/* The tool name in upper case, for the run rows and the "owned by" notice. */
static void tool_name_upper(app_pin_tool_t tool, char *out, size_t cap)
{
    const char *name = app_pins_tool_name(tool);
    size_t i = 0;
    for (; name[i] != '\0' && i + 1 < cap; i++) {
        out[i] = name[i] >= 'a' && name[i] <= 'z' ? (char)(name[i] - ('a' - 'A')) : name[i];
    }
    out[i] = '\0';
}

static bool is_instrument_gpio(int16_t gpio)
{
    for (size_t k = 0; k < sizeof(INSTRUMENT_GPIOS) / sizeof(INSTRUMENT_GPIOS[0]); k++) {
        if (INSTRUMENT_GPIOS[k] == gpio) {
            return true;
        }
    }
    return false;
}

/* A running tool holds the pin? */
static bool is_held_by_running(struct app_panel *panel, int16_t gpio)
{
    for (size_t t = 0; t < panel->status.ntools; t++) {
        const app_pins_grant_t *grant = &panel->status.tools[t];
        if (!grant->running) {
            continue;
        }
        for (uint8_t p = 0; p < grant->npins; p++) {
            if (grant->pins[p] == gpio) {
                return true;
            }
        }
    }
    return false;
}

/* The pin is an optional pin of a running, degraded tool and a running tool holds it, so the
 * degraded tool's UI marks it "owned by" that tool. Returns the holding tool. */
static bool is_contested(struct app_panel *panel, int16_t gpio, app_pin_tool_t *holder)
{
    for (size_t t = 0; t < panel->status.ntools; t++) {
        const app_pins_grant_t *grant = &panel->status.tools[t];
        if (!grant->running || !grant->degraded || grant->tool != APP_PIN_TOOL_ADC) {
            continue; /* Only ADC has optional pins for now (app_pins.c). */
        }
        bool optional = false;
        for (size_t k = 0; k < sizeof(ADC_OPTIONAL_GPIOS) / sizeof(ADC_OPTIONAL_GPIOS[0]); k++) {
            if (ADC_OPTIONAL_GPIOS[k] == gpio) {
                optional = true;
                break;
            }
        }
        if (!optional) {
            continue;
        }
        for (size_t u = 0; u < panel->status.ntools; u++) {
            const app_pins_grant_t *other = &panel->status.tools[u];
            if (!other->running) {
                continue;
            }
            for (uint8_t p = 0; p < other->npins; p++) {
                if (other->pins[p] == gpio) {
                    *holder = other->tool;
                    return true;
                }
            }
        }
    }
    return false;
}

/* The static fallback for a tap when no running tool holds the pin (R13b). */
static int gpio_fallback_tool(int16_t gpio)
{
    switch (gpio) {
    case 10: case 11: return APP_PIN_TOOL_UART;
    case 0:  case 1:  return APP_PIN_TOOL_I2C;
    case 46: case 47: return APP_PIN_TOOL_ADC;
    case 38:          return APP_PIN_TOOL_PWM;
    case 55: case 19: case 53: case 48: return APP_PIN_TOOL_SPI;
    default: return -1;
    }
}

/* The scene a tool owns. Every instrument tool has one; a tap on its pins
 * jumps there (R13b). */
static int tool_scene(app_pin_tool_t tool)
{
    switch (tool) {
    case APP_PIN_TOOL_UART:
        return APP_PANEL_SCENE_UART;
    case APP_PIN_TOOL_I2C:
        return APP_PANEL_SCENE_I2C;
    case APP_PIN_TOOL_SPI:
        return APP_PANEL_SCENE_SPI;
    case APP_PIN_TOOL_ADC:
        return APP_PANEL_SCENE_ADC;
    case APP_PIN_TOOL_PWM:
        return APP_PANEL_SCENE_PWM;
    default:
        return -1;
    }
}

/* ---- Connection ---- */

/* Only a network that is up has something to scan or type. */
static bool net_usable(const app_net_info_t *net)
{
    return (net->state == APP_NET_JOINED || net->state == APP_NET_OWN) && net->ip[0] != '\0';
}

static void want_net_message(struct app_panel *panel)
{
    const char *title = "Starting Wi-Fi";
    const char *note = "";
    const char *lines[3] = { "One moment", "The way to connect appears here soon.", "" };
    switch (panel->status.net.state) {
    case APP_NET_JOINING:
        title = "Connecting";
        lines[0] = "Joining the saved Wi-Fi";
        lines[1] = "If it cannot be reached, Mosaico starts its";
        lines[2] = "own network and shows it here.";
        break;
    case APP_NET_RETRYING:
        title = "Reconnecting";
        lines[0] = "The saved Wi-Fi was lost";
        lines[1] = "If it does not come back, Mosaico starts its";
        lines[2] = "own network and shows it here.";
        break;
    case APP_NET_FAILED:
        title = "No network";
        note = "Wi-Fi did not start";
        lines[0] = "The web page is not available";
        lines[1] = "Serial output still works on this screen.";
        lines[2] = "Press Retry Wi-Fi to try again.";
        break;
    default:
        break;
    }
    want_text(panel, TEXT_NET_TITLE, title);
    want_text(panel, TEXT_NET_NOTE, note);
    want_text(panel, TEXT_NET_NAME, note[0] ? "" : panel->status.net.ssid);
    for (int i = 0; i < 3; i++) {
        want_text(panel, TEXT_NET_LINE_0 + i, lines[i]);
    }
}

static void want_net_details(struct app_panel *panel)
{
    const app_net_info_t *net = &panel->status.net;
    const char *pin = panel->status.pin ? panel->status.pin : "";
    const bool own = net->state == APP_NET_OWN;
    const bool join = own && !panel->page_step;
    const bool long_address = strlen(net->ip) > 13; /* At the larger size. */

    want_text(panel, TEXT_NET_TITLE, own ? "Own network" : "Saved network");
    want_text(panel, TEXT_NET_NOTE, !join ? "" : net->own_chosen
              ? "Chosen instead of saved Wi-Fi" : "No saved Wi-Fi reached");
    want_text(panel, TEXT_NET_NAME, join ? "" : net->ssid);
    want_text(panel, TEXT_NET_HEADING, join ? "1. Scan to join the network"
              : own ? "2. Scan to open the page" : "Scan to open the page");
    want_text(panel, TEXT_NET_CAPTION_0, join ? "Network" : "Address");
    want_text(panel, TEXT_NET_VALUE_0, join ? net->ssid : long_address ? "" : net->ip);
    want_text(panel, TEXT_NET_ADDRESS_LONG, !join && long_address ? net->ip : "");
    want_text(panel, TEXT_NET_CAPTION_1, join ? "Password" : "PIN");
    want_text(panel, TEXT_NET_PASSWORD, join ? net->password : "");
    want_text(panel, TEXT_NET_PIN, join ? "" : pin);
    want_text(panel, TEXT_STEP, join ? "2. Open page" : "1. Join Wi-Fi");

    const esp_err_t err = join
                          ? app_net_wifi_qr(net->ssid, net->password, panel->qr_wanted, QR_TEXT_SIZE)
                          : app_net_page_qr(net->ip, pin, panel->qr_wanted, QR_TEXT_SIZE);
    if (err != ESP_OK) {
        wipe(panel->qr_wanted, sizeof(panel->qr_wanted));
    }
}

/* What lets someone in is held only while the system scene shows it. */
static void forget_net_details(struct app_panel *panel)
{
    want_text(panel, TEXT_NET_VALUE_0, "");
    want_text(panel, TEXT_NET_ADDRESS_LONG, "");
    want_text(panel, TEXT_NET_PASSWORD, "");
    want_text(panel, TEXT_NET_PIN, "");
    wipe(panel->qr_wanted, sizeof(panel->qr_wanted));
}

static void want_net(struct app_panel *panel)
{
    const app_net_state_t state = panel->status.net.state;
    if (state != panel->net_state) {
        panel->net_state = state;
        panel->net_guard_ticks = NET_GUARD_TICKS;
        panel->page_step = false;
    }
    const bool usable = net_usable(&panel->status.net);
    panel->wanted[MARK_NET_DETAILS] = usable;
    panel->wanted[MARK_NET_MESSAGE] = !usable;
    panel->wanted[MARK_NET_STEP] = state == APP_NET_OWN;
    panel->wanted[MARK_NET_USE_OWN] = state == APP_NET_JOINED;
    panel->wanted[MARK_NET_RETRY] = state == APP_NET_OWN || state == APP_NET_FAILED;
    if (!usable) {
        want_net_message(panel);
    }
    if (usable && panel->scene == APP_PANEL_SCENE_SYSTEM) {
        want_net_details(panel);
    } else {
        forget_net_details(panel);
    }
    wipe(&panel->status.net, sizeof(panel->status.net));
    panel->status.pin = NULL;
}

/* ---- I2C scene ---- */

/* One hex digit's value, or -1. The keypad only sends 0-9A-F, but a field keeps
 * whatever was typed into it. */
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* The hex digits in `hex`, as bytes; stops at the first odd or invalid digit. */
static void i2c_parse_hex(const char *hex, uint8_t *out, size_t cap, size_t *n)
{
    size_t count = 0;
    const size_t len = strlen(hex);
    for (size_t i = 0; i + 1 < len && count < cap; i += 2) {
        const int hi = hex_val(hex[i]);
        const int lo = hex_val(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            break;
        }
        out[count++] = (uint8_t)((hi << 4) | lo);
    }
    *n = count;
}

/* `len` bytes as hex, space separated; past I2C_OUT_SHOW bytes it ends in "...". */
static void i2c_render_hex(const uint8_t *bytes, size_t len, char *out, size_t cap)
{
    const size_t show = len > I2C_OUT_SHOW ? I2C_OUT_SHOW : len;
    size_t used = 0;
    for (size_t i = 0; i < show && used + 3 < cap; i++) {
        used += (size_t)snprintf(out + used, cap - used, "%s%02X", i > 0 ? " " : "", bytes[i]);
    }
    if (len > show) {
        snprintf(out + used, cap - used, " ...");
    }
}

/* The scan the panel queued has run: the snapshot holds its hits now. */
static void i2c_scan_done(struct app_panel *panel)
{
    if (panel->status.i2c.last_result != 0) {
        raise_alert(&panel->i2c_alert, "Scan failed");
        panel->i2c_scan_note[0] = '\0';
        return;
    }
    const size_t found = panel->status.i2c.nhits;
    if (found == 0) {
        snprintf(panel->i2c_scan_note, sizeof(panel->i2c_scan_note), "No devices found");
    } else if (found <= I2C_HIT_ROWS) {
        snprintf(panel->i2c_scan_note, sizeof(panel->i2c_scan_note),
                 "%" PRIu64 " device%s found", (uint64_t)found, found == 1 ? "" : "s");
    } else {
        snprintf(panel->i2c_scan_note, sizeof(panel->i2c_scan_note),
                 "%" PRIu64 " devices, %u shown", (uint64_t)found, (unsigned)I2C_HIT_ROWS);
    }
}

/* The comm sheet's fields, from the editing state. */
static void want_i2c_comm(struct app_panel *panel)
{
    char text[16];
    if (panel->i2c_addr != 0) {
        snprintf(text, sizeof(text), "0x%02X", panel->i2c_addr);
    } else {
        text[0] = '\0';
    }
    want_text(panel, TEXT_I2C_COMM_TITLE, text);
    want_text(panel, TEXT_I2C_REG, panel->i2c_reg);
    want_text(panel, TEXT_I2C_WIDTH, panel->i2c_width == 16 ? "16" : "8");
    want_text(panel, TEXT_I2C_DATA, panel->i2c_data);
    want_text(panel, TEXT_I2C_OUT, panel->i2c_out);
    snprintf(text, sizeof(text), "%u", panel->i2c_len);
    want_text(panel, TEXT_I2C_LEN, text);
}

/* The I2C scene: the scan results, the status line and the comm sheet. The run
 * marker and the scan lamp follow the snapshot; the sheets open on their taps. */
static void want_i2c(struct app_panel *panel)
{
    const app_i2c_state_t *i2c = &panel->status.i2c;
    const size_t shown = i2c->nhits < I2C_HIT_ROWS ? i2c->nhits : I2C_HIT_ROWS;
    for (size_t row = 0; row < I2C_HIT_ROWS; row++) {
        char text[TEXT_SIZE];
        if (row < shown) {
            const uint8_t addr = i2c->hits[row].addr;
            if (addr >= 0x50 && addr <= 0x57) { /* A slot EEPROM may sit here. */
                snprintf(text, sizeof(text), "0x%02X EEPROM?", addr);
            } else {
                snprintf(text, sizeof(text), "0x%02X", addr);
            }
        } else {
            text[0] = '\0';
        }
        want_text(panel, TEXT_I2C_HIT_FIRST + row, text);
    }
    const bool scanning = i2c->scanning || panel->i2c_scan_pending;
    want_note(panel, TEXT_I2C_NOTE, TEXT_I2C_ALERT, &panel->i2c_alert,
              scanning ? "Scanning 0x03-0x77..." : panel->i2c_scan_note);
    panel->wanted[MARK_I2C_RUNMK] = i2c->running;
    panel->wanted[MARK_I2C_SCAN_LAMP] = scanning;
    panel->wanted[MARK_I2C_ON_RATE_100K] = i2c->rate_hz == APP_I2C_RATE_DEFAULT_HZ;
    panel->wanted[MARK_I2C_ON_RATE_400K] = i2c->rate_hz == APP_I2C_RATE_MAX_HZ;
    want_i2c_comm(panel);
}

/* ---- SPI scene ---- */

/* A clock as the views show it: MHz above 1 MHz, kHz below. */
static void spi_clock_text(uint32_t hz, char *out, size_t cap)
{
    if (hz >= 1000000) {
        snprintf(out, cap, "%" PRIu32 " MHz", hz / 1000000);
    } else {
        snprintf(out, cap, "%" PRIu32 " kHz", hz / 1000);
    }
}

/* The op sheet's fields, from the editing state. */
static void want_spi_op_sheet(struct app_panel *panel)
{
    char text[16];
    const char *title;
    switch (panel->spi_mode) {
    case SPI_OP_WRITE:
        title = "WRITE";
        break;
    case SPI_OP_ERASE:
        title = "ERASE";
        break;
    default:
        title = "READ";
        break;
    }
    want_text(panel, TEXT_SPI_OP_TITLE, title);
    want_text(panel, TEXT_SPI_ADDR, panel->spi_addr);
    want_text(panel, TEXT_SPI_DATA, panel->spi_data);
    want_text(panel, TEXT_SPI_OUT, panel->spi_out);
    snprintf(text, sizeof(text), "%u", panel->spi_len);
    want_text(panel, TEXT_SPI_LEN, text);
}

/* The chip erase a tap queued has run: the snapshot holds its result now. */
static void spi_erase_done(struct app_panel *panel)
{
    const uint16_t result = panel->status.spi.erase_result;
    if (result == ESP_OK) {
        drop_key_alerts(&panel->spi_alert); /* A success clears the last failure. */
        snprintf(panel->spi_result, sizeof(panel->spi_result), "chip erased");
        snprintf(panel->spi_out, sizeof(panel->spi_out), "chip erased");
        return;
    }
    /* NONE means the driver never started the erase — the bus went down between
     * the tap and the erase task — so the panel says so instead of a code. Both
     * texts fit the 48-byte sheet line; the result line and the alert share one. */
    if (result == APP_SPI_ERASE_RESULT_NONE) {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Erase not started");
        snprintf(panel->spi_out, sizeof(panel->spi_out), "Erase not started");
    } else {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Erase failed 0x%03x",
                 (unsigned)result);
        snprintf(panel->spi_out, sizeof(panel->spi_out), "Erase failed 0x%03x",
                 (unsigned)result);
    }
    raise_alert(&panel->spi_alert, panel->spi_alert_text);
    snprintf(panel->spi_result, sizeof(panel->spi_result), "%s", panel->spi_alert_text);
}

/* The SPI scene: the ID readout, the bus state line and the last result. The run
 * marker and the clock marks follow the snapshot; the sheets open on their taps. */
static void want_spi(struct app_panel *panel)
{
    const app_spi_state_t *spi = &panel->status.spi;
    char text[TEXT_SIZE];
    if (spi->have_jedec) {
        snprintf(text, sizeof(text), "%02X %02X %02X", spi->jedec[0], spi->jedec[1],
                 spi->jedec[2]);
    } else {
        text[0] = '\0';
    }
    want_text(panel, TEXT_SPI_ID, text);
    if (!spi->running) {
        snprintf(text, sizeof(text), "Bus down");
    } else {
        char clock[16];
        spi_clock_text(spi->clock_hz, clock, sizeof(clock));
        snprintf(text, sizeof(text), "Bus up at %s%s", clock,
                 spi->wiring_warning ? " - wiring!" : "");
    }
    want_text(panel, TEXT_SPI_STATE, text);
    want_text(panel, TEXT_SPI_RESULT, panel->spi_result);
    want_note(panel, TEXT_SPI_NOTE, TEXT_SPI_ALERT, &panel->spi_alert, "");
    panel->wanted[MARK_SPI_RUNMK] = spi->running;
    panel->wanted[MARK_SPI_ON_CLOCK_100K] = spi->clock_hz == APP_SPI_CLOCK_MIN_HZ;
    panel->wanted[MARK_SPI_ON_CLOCK_1M] = spi->clock_hz == 1000000;
    panel->wanted[MARK_SPI_ON_CLOCK_10M] = spi->clock_hz == APP_SPI_CLOCK_DEFAULT_HZ;
    panel->wanted[MARK_SPI_ON_CLOCK_40M] = spi->clock_hz == APP_SPI_CLOCK_MAX_HZ;
    want_spi_op_sheet(panel);
}

/* ---- ADC scene ---- */

/* The ADC scene: the four channel rows, the state and capture lines and the
 * Capture key's label. The run marker and the sheet's marks follow the
 * snapshot; the sheet opens on its taps. A row shows the live value with its
 * min/max/mean, or why it cannot: the channel is off, the tool is stopped, or
 * the pin is held by another tool (the degraded case). */
static void want_adc(struct app_panel *panel)
{
    const app_adc_state_t *adc = &panel->status.adc;
    char text[TEXT_SIZE];
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        const app_adc_channel_t *c = &adc->ch[ch];
        if (!c->enabled) {
            snprintf(text, sizeof(text), "CH%u %d  off", (unsigned)ch, (int)ADC_GPIOS[ch]);
        } else if (!adc->running) {
            snprintf(text, sizeof(text), "CH%u %d  --", (unsigned)ch, (int)ADC_GPIOS[ch]);
        } else if (!c->active) {
            snprintf(text, sizeof(text), "CH%u %d  no pin", (unsigned)ch, (int)ADC_GPIOS[ch]);
        } else {
            /* The documented model is bipolar (-2 V..+2 V), so the readings print signed. */
            snprintf(text, sizeof(text), "CH%u %d  %4d mV  %4d/%4d/%4d%s", (unsigned)ch,
                     (int)ADC_GPIOS[ch], (int)c->mv, (int)c->min_mv, (int)c->max_mv,
                     (int)c->mean_mv, c->hold ? " HOLD" : "");
        }
        want_text(panel, TEXT_ADC_CH_FIRST + ch, text);
    }
    if (!adc->running) {
        snprintf(text, sizeof(text), "Stopped");
    } else {
        snprintf(text, sizeof(text), "Sampling %" PRIu32 " S/s, avg x%u", adc->rate_hz,
                 (unsigned)adc->averaging);
    }
    want_text(panel, TEXT_ADC_STATE, text);
    switch (adc->capture_state) {
    case APP_ADC_CAPTURE_ARMED:
        snprintf(text, sizeof(text), "Capture armed: waiting for the trigger");
        break;
    case APP_ADC_CAPTURE_CAPTURING:
        snprintf(text, sizeof(text), "Capturing: %" PRIu64 " samples", adc->capture_captured);
        break;
    case APP_ADC_CAPTURE_DONE:
        if (adc->capture_partial) {
            snprintf(text, sizeof(text), "Capture done: %" PRIu64 " samples, %" PRIu64 " dropped"
                     " (partial)", adc->capture_captured, adc->capture_dropped);
        } else {
            snprintf(text, sizeof(text), "Capture done: %" PRIu64 " samples",
                     adc->capture_captured);
        }
        break;
    default:
        text[0] = '\0';
        break;
    }
    want_text(panel, TEXT_ADC_CAPTURE, text);
    const bool capturing = adc->capture_state == APP_ADC_CAPTURE_ARMED ||
                           adc->capture_state == APP_ADC_CAPTURE_CAPTURING;
    want_text(panel, TEXT_ADC_CAPTURE_KEY, capturing ? "Stop" : "Capture");
    /* B1: this target ships no calibration scheme, so the scene carries the caveat the
     * web shows, while the snapshot says calibrated=false. A calibrated target has none. */
    want_note(panel, TEXT_ADC_NOTE, TEXT_ADC_ALERT, &panel->adc_alert,
              adc->calibrated ? "" : "Uncalibrated: mV are indicative; raw counts are exact");
    panel->wanted[MARK_ADC_RUNMK] = adc->running;
    panel->wanted[MARK_ADC_ON_RATE_1] = adc->rate_hz == 1;
    panel->wanted[MARK_ADC_ON_RATE_10] = adc->rate_hz == 10;
    panel->wanted[MARK_ADC_ON_RATE_50] = adc->rate_hz == 50;
    panel->wanted[MARK_ADC_ON_RATE_200] = adc->rate_hz == 200;
    panel->wanted[MARK_ADC_ON_AVG_1] = adc->averaging == 1;
    panel->wanted[MARK_ADC_ON_AVG_4] = adc->averaging == 4;
    panel->wanted[MARK_ADC_ON_AVG_16] = adc->averaging == 16;
    panel->wanted[MARK_ADC_ON_AVG_64] = adc->averaging == 64;
    panel->wanted[MARK_ADC_ON_CH_2] = adc->ch[2].enabled;
    panel->wanted[MARK_ADC_ON_CH_3] = adc->ch[3].enabled;
}

/* The signal scene's rows. Each mode row shows its mode's key values and carries
 * a "> " marker while the mode is selected; the FREQ row shows the counter's live
 * readout while the tool runs in FREQ mode. The state line names what is running;
 * the pattern line summarises the loaded pattern, which only the web can load. */
static void want_signal(struct app_panel *panel)
{
    const app_signal_state_t *sig = &panel->status.sig;
    char text[TEXT_SIZE];

    /* Duty as "50.0 %": the milli-% keeps one decimal, which is its step. */
    const uint32_t duty_int = sig->duty_millipct / 1000;
    const uint32_t duty_frac = (sig->duty_millipct % 1000) / 100;

    snprintf(text, sizeof(text), "%sPWM  %" PRIu32 " Hz  %" PRIu32 ".%" PRIu32 " %%",
             sig->mode == APP_SIG_MODE_PWM ? "> " : "  ", sig->freq_hz, duty_int, duty_frac);
    want_text(panel, TEXT_PWM_ROW_PWM, text);

    if (sig->mode == APP_SIG_MODE_FREQ) {
        if (!sig->running) {
            snprintf(text, sizeof(text), "> FREQ  --"); /* The readout died with the stop. */
        } else if (sig->freq.hz > 0) {
            snprintf(text, sizeof(text),
                     "> FREQ  %" PRIu32 " Hz  %" PRIu32 ".%" PRIu32 " %%%s", sig->freq.hz,
                     sig->freq.duty_millipct / 1000, (sig->freq.duty_millipct % 1000) / 100,
                     sig->freq.stable ? " stable" : "");
        } else {
            snprintf(text, sizeof(text), "> FREQ  measuring...");
        }
    } else {
        snprintf(text, sizeof(text), "  FREQ  --");
    }
    want_text(panel, TEXT_PWM_ROW_FREQ, text);

    if (sig->pattern_runs == 0) {
        snprintf(text, sizeof(text), "%sRMT  no pattern",
                 sig->mode == APP_SIG_MODE_RMT ? "> " : "  ");
    } else if (sig->pattern_total_us >= 1000000) {
        snprintf(text, sizeof(text), "%sRMT  %" PRIu32 " runs  %" PRIu32 ".%" PRIu32 " s  "
                 "%" PRIu32 " Hz", sig->mode == APP_SIG_MODE_RMT ? "> " : "  ", sig->pattern_runs,
                 sig->pattern_total_us / 1000000, (sig->pattern_total_us / 100000) % 10,
                 sig->pattern_repeat_hz);
    } else {
        snprintf(text, sizeof(text), "%sRMT  %" PRIu32 " runs  %" PRIu32 " us  %" PRIu32 " Hz",
                 sig->mode == APP_SIG_MODE_RMT ? "> " : "  ", sig->pattern_runs,
                 sig->pattern_total_us, sig->pattern_repeat_hz);
    }
    want_text(panel, TEXT_PWM_ROW_RMT, text);

    if (!sig->running) {
        snprintf(text, sizeof(text), "Stopped");
    } else {
        switch (sig->mode) {
        case APP_SIG_MODE_FREQ:
            snprintf(text, sizeof(text), "Counting on GPIO38");
            break;
        case APP_SIG_MODE_RMT:
            snprintf(text, sizeof(text), "Pattern repeating on GPIO38");
            break;
        default:
            snprintf(text, sizeof(text), "Output up: %" PRIu32 " Hz, %" PRIu32 ".%" PRIu32 " %%",
                     sig->freq_hz, duty_int, duty_frac);
            break;
        }
    }
    want_text(panel, TEXT_PWM_STATE, text);

    if (sig->pattern_runs == 0) {
        snprintf(text, sizeof(text), "Pattern: none loaded");
    } else if (sig->pattern_total_us >= 1000000) {
        snprintf(text, sizeof(text), "Pattern: %" PRIu32 " runs, %" PRIu32 ".%" PRIu32 " s, "
                 "repeat %" PRIu32 " Hz", sig->pattern_runs, sig->pattern_total_us / 1000000,
                 (sig->pattern_total_us / 100000) % 10, sig->pattern_repeat_hz);
    } else {
        snprintf(text, sizeof(text), "Pattern: %" PRIu32 " runs, %" PRIu32 " us, repeat %" PRIu32
                 " Hz", sig->pattern_runs, sig->pattern_total_us, sig->pattern_repeat_hz);
    }
    want_text(panel, TEXT_PWM_PATTERN, text);

    /* B1: at the 100 kHz top end the LEDC divider cannot realize 0.1 % duty steps,
     * so the scene carries the caveat the component README documents. */
    want_note(panel, TEXT_PWM_NOTE, TEXT_PWM_ALERT, &panel->signal_alert,
              "Above 78 kHz the duty step is 0.2 %, not 0.1 %");

    panel->wanted[MARK_PWM_RUNMK] = sig->running;
    panel->wanted[MARK_PWM_ON_FREQ_1K] = sig->freq_hz == 1000;
    panel->wanted[MARK_PWM_ON_FREQ_10K] = sig->freq_hz == 10000;
    panel->wanted[MARK_PWM_ON_FREQ_100K] = sig->freq_hz == 100000;
    panel->wanted[MARK_PWM_ON_DUTY_0] = sig->duty_millipct == 0;
    panel->wanted[MARK_PWM_ON_DUTY_25] = sig->duty_millipct == 25000;
    panel->wanted[MARK_PWM_ON_DUTY_50] = sig->duty_millipct == 50000;
    panel->wanted[MARK_PWM_ON_DUTY_75] = sig->duty_millipct == 75000;
    panel->wanted[MARK_PWM_ON_DUTY_100] = sig->duty_millipct == 100000;
}

static void qr_completed(esp_gsp_handle_t ui, uint16_t bind, gsp_err_t status, void *ctx)
{
    (void)ui;
    (void)bind;
    struct app_panel *panel = ctx;
    atomic_store(&panel->qr_state, status == GSP_OK ? QR_READY : QR_FAILED);
}

/* An encoded image. It is as secret as the code it shows. */
typedef struct {
    size_t size; /* Of the whole allocation. */
    uint8_t data[];
} image_t;

/* May run on another task. */
static void release_image(void *ctx)
{
    image_t *image = ctx;
    wipe(image, image->size);
    free(image);
}

/* Hands the image of the code in modules to GSP, or the blank one for size 0.
 * Returns the resulting state. */
static qr_state_t submit_image(struct app_panel *panel, int size)
{
    const size_t image_size = sizeof(image_t) + app_panel_qr_bound(size);
    image_t *image = malloc(image_size);
    if (!image) {
        return QR_FAILED;
    }
    image->size = image_size;
    const size_t len = app_panel_qr_encode(size > 0 ? panel->modules : NULL, size, image->data);
    const esp_gsp_image_options_t options = {
        .ownership = ESP_GSP_IMAGE_TAKE, /* Released by GSP once accepted. */
        .on_release = release_image,
        .release_ctx = image,
        .on_complete = qr_completed,
        .complete_ctx = panel,
    };
    atomic_store(&panel->qr_state, QR_BUSY); /* Completion may come before the call returns. */
    const esp_gsp_err_t err = esp_gsp_set_image_ex(panel->ui, GSP_SYSTEM_BIND_QR, image->data, len,
                                                   &options);
    if (err == ESP_GSP_OK) {
        return atomic_load(&panel->qr_state);
    }
    release_image(image);
    return err == ESP_GSP_ERR_TIMEOUT ? QR_IDLE : QR_FAILED; /* Queue full: try again. */
}

static qr_state_t submit_code(struct app_panel *panel)
{
    int size = 0;
    qr_state_t state = QR_FAILED;
    if (panel->ports.qr(panel->ports.ctx, panel->qr_text, panel->modules,
                        sizeof(panel->modules), &size) == ESP_OK &&
            size > 0 && size <= APP_PANEL_QR_MAX_MODULES) {
        state = submit_image(panel, size);
        panel->gsp_has_code = true;
    }
    wipe(panel->modules, sizeof(panel->modules));
    return state;
}

/* With no code wanted and no image being decoded: forgets the code here, and has
 * GSP replace its image. A failed replacement is repeated with the next status. */
static qr_state_t forget_code(struct app_panel *panel, qr_state_t state)
{
    if (panel->qr_text[0] != '\0') {
        wipe(panel->qr_text, sizeof(panel->qr_text));
        state = QR_IDLE;
    } else if (state == QR_READY) {
        panel->gsp_has_code = false;
        state = QR_IDLE;
    }
    if (panel->gsp_has_code && (state == QR_IDLE || panel->status_ticks == STATUS_TICKS)) {
        state = submit_image(panel, 0);
    }
    return state;
}

/* One image at a time; a code is visible only while its text is the wanted one. */
static void update_qr(struct app_panel *panel)
{
    qr_state_t state = atomic_load(&panel->qr_state);
    const bool wanted = panel->qr_wanted[0] != '\0';
    if (state != QR_BUSY) {
        if (!wanted) {
            state = forget_code(panel, state);
        } else if (state == QR_IDLE || strcmp(panel->qr_text, panel->qr_wanted) != 0) {
            memcpy(panel->qr_text, panel->qr_wanted, sizeof(panel->qr_text));
            state = submit_code(panel);
        }
        /* In the other states the completion sets it, perhaps at this moment. */
        if (state == QR_IDLE || state == QR_FAILED) {
            atomic_store(&panel->qr_state, state);
        }
    }
    const bool current = strcmp(panel->qr_text, panel->qr_wanted) == 0;
    panel->wanted[MARK_QR_BOX] = wanted && current && state == QR_READY;
    want_text(panel, TEXT_QR_NOTE, !wanted || (current && state == QR_FAILED)
              ? "No code: type the details" : "Drawing the code");
}

static uint8_t changed_settings(const app_uart_settings_t *a, const app_uart_settings_t *b)
{
    return (uint8_t)((a->baud != b->baud ? SETTING_BAUD : 0) |
                     (a->data_bits != b->data_bits ? SETTING_DATA_BITS : 0) |
                     (a->parity != b->parity ? SETTING_PARITY : 0) |
                     (a->stop_bits != b->stop_bits ? SETTING_STOP_BITS : 0));
}

static void refresh_status(struct app_panel *panel)
{
    memset(&panel->status, 0, sizeof(panel->status));
    panel->ports.status(panel->ports.ctx, &panel->status);
    panel->status.scene = panel->scene;
    panel->status_ticks = STATUS_TICKS;
    panel->pending &= changed_settings(&panel->requested, &panel->status.uart);
    if (panel->i2c_scan_pending && !panel->status.i2c.scanning) {
        /* The scan a tap queued has run; a scan faster than the status tick
         * still ends here, with its hits already in the snapshot. */
        panel->i2c_scan_pending = false;
        i2c_scan_done(panel);
    }
    if (panel->spi_erase_pending && !panel->status.spi.erasing) {
        /* The erase a tap queued has run; the port's busy flag covers the
         * handoff from the tap to the erase task, so this fires only once it
         * is over, with the result already in the snapshot. */
        panel->spi_erase_pending = false;
        spi_erase_done(panel);
    }
    want_uart(panel);
    want_net(panel);
}

/* ---- Scene chrome and the system scene's extra content ---- */

/* The AI button toggles between the two confirmed chrome states (R12): the strip visible
 * with the keys hidden, or the keys visible with the strip hidden. The status strip names
 * the tool and shows its key rate. UART shows its baud, I2C its bus rate in kHz,
 * SPI its clock and ADC its live rate; the system scene has no single tool, so its rate
 * stays blank. The
 * run marker and the lamps are authored static, so the panel does not touch them;
 * they hide with the strip container in the keys state. */
static void sync_chrome(struct app_panel *panel)
{
    panel->wanted[MARK_STRIP] = panel->chrome == APP_CHROME_STRIP;
    panel->wanted[MARK_SOFTKEYS] = panel->chrome == APP_CHROME_KEYS;
    if (panel->scene == APP_PANEL_SCENE_UART) {
        want_text(panel, TEXT_STRIP_LABEL, "UART");
        char rate[16];
        snprintf(rate, sizeof(rate), "%" PRIu32, panel->status.uart.baud);
        want_text(panel, TEXT_RATE, rate);
    } else if (panel->scene == APP_PANEL_SCENE_I2C) {
        want_text(panel, TEXT_STRIP_LABEL, "I2C");
        char rate[16];
        snprintf(rate, sizeof(rate), "%" PRIu32 " kHz", panel->status.i2c.rate_hz / 1000);
        want_text(panel, TEXT_RATE, rate);
    } else if (panel->scene == APP_PANEL_SCENE_SPI) {
        want_text(panel, TEXT_STRIP_LABEL, "SPI");
        char rate[16];
        spi_clock_text(panel->status.spi.clock_hz, rate, sizeof(rate));
        if (panel->status.spi.wiring_warning) {
            strncat(rate, "!", sizeof(rate) - strlen(rate) - 1);
        }
        want_text(panel, TEXT_RATE, rate);
    } else if (panel->scene == APP_PANEL_SCENE_ADC) {
        want_text(panel, TEXT_STRIP_LABEL, "ADC");
        char rate[16];
        snprintf(rate, sizeof(rate), "%" PRIu32 " S/s", panel->status.adc.rate_hz);
        want_text(panel, TEXT_RATE, rate);
    } else if (panel->scene == APP_PANEL_SCENE_PWM) {
        /* The strip keeps the output state visible while the tool is active: the
         * counter's live readout in FREQ mode, the repeat rate in RMT mode, the
         * set frequency otherwise; the run marker shows that it runs at all. */
        want_text(panel, TEXT_STRIP_LABEL, "PWM");
        char rate[16];
        const app_signal_state_t *sig = &panel->status.sig;
        if (sig->mode == APP_SIG_MODE_FREQ) {
            if (sig->running && sig->freq.hz > 0) {
                snprintf(rate, sizeof(rate), "%" PRIu32 " Hz", sig->freq.hz);
            } else {
                snprintf(rate, sizeof(rate), "--");
            }
        } else if (sig->mode == APP_SIG_MODE_RMT) {
            snprintf(rate, sizeof(rate), "%" PRIu32 " Hz", sig->pattern_repeat_hz);
        } else {
            snprintf(rate, sizeof(rate), "%" PRIu32 " Hz", sig->freq_hz);
        }
        want_text(panel, TEXT_RATE, rate);
    } else {
        want_text(panel, TEXT_STRIP_LABEL, "System");
        want_text(panel, TEXT_RATE, "");
    }
}

/* Colors each wiring cell from the arbiter snapshot and marks the contested pins. GSP has no
 * dashed border, so power pins take the dim color; the fn label carries the "owned by" notice. */
static void sync_wiring(struct app_panel *panel)
{
    for (int i = 0; i < CELLS_COUNT; i++) {
        uint32_t color;
        const char *fn;
        char owned[32];
        if (CELLS[i].gpio < 0) {
            color = COLOR_DIM; /* A power pin. */
            fn = CELLS[i].fn;
        } else {
            app_pin_tool_t holder;
            if (is_contested(panel, CELLS[i].gpio, &holder)) {
                char upper[8];
                tool_name_upper(holder, upper, sizeof(upper));
                snprintf(owned, sizeof(owned), "owned by %s", upper);
                color = COLOR_HELD;
                fn = owned;
            } else if (is_held_by_running(panel, CELLS[i].gpio)) {
                color = COLOR_ACCENT;
                fn = CELLS[i].fn;
            } else if (!is_instrument_gpio(CELLS[i].gpio)) {
                color = COLOR_DIM; /* Unused or codec-muxed. */
                fn = CELLS[i].fn;
            } else {
                color = COLOR_IDLE; /* An instrument pin, its tool not running. */
                fn = CELLS[i].fn;
            }
        }
        cell_slot_t *slot = &panel->cells[i];
        if (slot->color != color &&
                esp_gsp_set_color(panel->ui, CELLS[i].cell, color) == ESP_GSP_OK) {
            slot->color = color;
        }
        if ((!slot->fn_known || strcmp(slot->fn, fn) != 0) &&
                esp_gsp_set_text(panel->ui, CELLS[i].fn_bind, fn) == ESP_GSP_OK) {
            memcpy(slot->fn, fn, strlen(fn) + 1);
            slot->fn_known = true;
        }
    }
}

/* The running-tool rows list the stoppable tools in tool-enum order; a row shows its tool's
 * name while it runs, and its stop button appears with it. UART is never listed. */
static void want_run_rows(struct app_panel *panel)
{
    for (int slot = 0; slot < RUN_SLOTS; slot++) {
        const app_pin_tool_t tool = STOPPABLE[slot];
        bool running = false;
        for (size_t t = 0; t < panel->status.ntools; t++) {
            if (panel->status.tools[t].tool == tool) {
                running = panel->status.tools[t].running;
                break;
            }
        }
        char name[12];
        if (running) {
            tool_name_upper(tool, name, sizeof(name));
        } else {
            name[0] = '\0';
        }
        want_text(panel, TEXT_RUN_FIRST + slot, name);
        panel->wanted[MARK_RUN_STOP_FIRST + slot] = running;
    }
}

static void want_suite_info(struct app_panel *panel)
{
    const app_record_stats_t stats = app_record_stats(panel->ports.record);
    const uint64_t used = stats.head - stats.tail;
    const uint64_t free_bytes = stats.capacity > used ? stats.capacity - used : 0;
    char info[48];
    snprintf(info, sizeof(info), "record %" PRIu64 " kB free", free_bytes / 1024);
    want_text(panel, TEXT_SUITE_INFO, info);
}

/* Bind ids are scene-local, so a scene change re-sends every element: the shown state above
 * describes the scene just left, not the one arriving. */
static void resync_all(struct app_panel *panel)
{
    for (size_t i = 0; i < TEXT_COUNT; i++) {
        panel->texts[i].known = false;
        /* The diff cache must not keep a secret of the scene being left: a bind the
         * new scene lacks is never sent again, so its last text is cleared here. */
        memset(panel->texts[i].shown, 0, sizeof(panel->texts[i].shown));
    }
    for (size_t i = 0; i < MARK_COUNT; i++) {
        panel->shown[i] = SHOWN_UNKNOWN;
    }
    for (int i = 0; i < CELLS_COUNT; i++) {
        panel->cells[i].color = COLOR_UNKNOWN;
        panel->cells[i].fn_known = false;
    }
}

/* Runs after every event and tick, so that an action shows at once. */
static void update_ui(struct app_panel *panel)
{
    char note[TEXT_SIZE];
    format_note(panel, note, sizeof(note));
    want_note(panel, TEXT_NOTE, TEXT_ALERT, &panel->output_alert, note);
    want_note(panel, TEXT_SERIAL_NOTE, TEXT_SERIAL_ALERT, &panel->serial_alert,
              "Changes apply at once");
    if (panel->scene == APP_PANEL_SCENE_UART) {
        want_rows(panel);
    } else if (panel->scene == APP_PANEL_SCENE_I2C) {
        want_i2c(panel);
    } else if (panel->scene == APP_PANEL_SCENE_SPI) {
        want_spi(panel);
    } else if (panel->scene == APP_PANEL_SCENE_ADC) {
        want_adc(panel);
    } else if (panel->scene == APP_PANEL_SCENE_PWM) {
        want_signal(panel);
    }
    panel->wanted[MARK_PAUSED] = panel->paused;
    sync_chrome(panel);
    update_qr(panel);
    if (panel->scene == APP_PANEL_SCENE_SYSTEM) {
        sync_wiring(panel);
        want_run_rows(panel);
        want_suite_info(panel);
    }
    sync_ui(panel);
}

/* Applies the button events posted since the last tick. This runs on the UI loop, so the
 * button task never waits on it: an empty ring is simply skipped, and a full one means
 * the UI loop has stalled (see app_panel_post_button). */
static void drain_buttons(struct app_panel *panel)
{
    for (;;) {
        const unsigned read = panel->button_read; /* Only the UI loop advances it. */
        if (read == atomic_load_explicit(&panel->button_write, memory_order_acquire)) {
            return;
        }
        /* The producer stores event + 1 before advancing the write index, so a slot the
         * read index may reach is never empty. */
        const int stored =
            atomic_load_explicit(&panel->button_slots[read & (BUTTON_SLOTS - 1)], memory_order_relaxed);
        panel->button_read = read + 1;
        const app_chrome_event_t event = (app_chrome_event_t)(stored - 1);
        if (event == APP_CHROME_UART_HOME) {
            /* A long press goes to the UART scene through the owner's port, and never
             * touches the chrome state. */
            panel->ports.scene_goto(panel->ports.ctx, APP_PANEL_SCENE_UART);
        } else {
            app_panel_chrome_apply(&panel->chrome, event);
        }
    }
}

static void tick(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    struct app_panel *panel = ctx;
    remember_position(panel);
    if (!panel->paused) {
        read_record(panel);
    }
    if (panel->scene == APP_PANEL_SCENE_UART) {
        age_alert(&panel->output_alert); /* Elsewhere it waits to be seen. */
    }
    if (panel->scene == APP_PANEL_SCENE_I2C) {
        age_alert(&panel->i2c_alert); /* Elsewhere it waits to be seen. */
    }
    if (panel->scene == APP_PANEL_SCENE_SPI) {
        age_alert(&panel->spi_alert); /* Elsewhere it waits to be seen. */
    }
    if (panel->scene == APP_PANEL_SCENE_ADC) {
        age_alert(&panel->adc_alert); /* Elsewhere it waits to be seen. */
    }
    if (panel->scene == APP_PANEL_SCENE_PWM) {
        age_alert(&panel->signal_alert); /* Elsewhere it waits to be seen. */
    }
    age_alert(&panel->serial_alert);
    if (panel->request_ticks > 0 && --panel->request_ticks == 0) {
        panel->pending = 0;
    }
    if (panel->net_guard_ticks > 0) {
        panel->net_guard_ticks--;
    }
    if (panel->status_ticks > 0) {
        panel->status_ticks--;
    }
    if (panel->status_ticks == 0) {
        refresh_status(panel);
    }
    drain_buttons(panel);
    update_ui(panel);
}

/* Changes one setting. The others are those in force now, which the web page may just
 * have changed, except for earlier presses that are still being applied: without them a
 * quick second press would undo the first. */
static void change_setting(struct app_panel *panel, gsp_uart_action_t action, uint32_t value)
{
    refresh_status(panel);
    app_uart_settings_t *settings = &panel->requested;
    const app_uart_settings_t *current = &panel->status.uart;
    if (!(panel->pending & SETTING_BAUD)) {
        settings->baud = current->baud;
    }
    if (!(panel->pending & SETTING_DATA_BITS)) {
        settings->data_bits = current->data_bits;
    }
    if (!(panel->pending & SETTING_PARITY)) {
        settings->parity = current->parity;
    }
    if (!(panel->pending & SETTING_STOP_BITS)) {
        settings->stop_bits = current->stop_bits;
    }
    switch (action) {
    case GSP_UART_ACTION_BAUD:
        settings->baud = value;
        break;
    case GSP_UART_ACTION_DATA_BITS:
        settings->data_bits = (uint8_t)value;
        break;
    case GSP_UART_ACTION_PARITY:
        settings->parity = (char)value;
        break;
    default:
        settings->stop_bits = (uint8_t)value;
        break;
    }
    if (panel->ports.apply(panel->ports.ctx, settings) == ESP_OK) {
        panel->pending = changed_settings(settings, current);
        panel->request_ticks = REQUEST_TICKS;
    } else {
        panel->pending = 0;
        raise_alert(&panel->serial_alert, "Busy: not changed");
    }
    refresh_status(panel);
}

/* The two buttons share a place. The second tap on one must not press the other, which
 * undoes the first, so neither works just after the network has changed. */
static void press_net_button(struct app_panel *panel, void (*request)(void *ctx))
{
    if (panel->net_guard_ticks == 0) {
        request(panel->ports.ctx);
    }
    refresh_status(panel);
}

/* A tap on a lit instrument pin goes to the owning tool's scene (R13b): the tool holding the
 * pin now, else the static map. A tool without a scene yet gets no tap. */
static void handle_pin_tap(struct app_panel *panel, uint32_t pin_arg)
{
    int16_t gpio = -1;
    for (int i = 0; i < CELLS_COUNT; i++) {
        if (CELLS[i].pin_arg == pin_arg) {
            gpio = CELLS[i].gpio;
            break;
        }
    }
    if (gpio < 0) {
        return; /* A power pin: no tool owns it. */
    }
    int tool = -1;
    for (size_t t = 0; t < panel->status.ntools && tool < 0; t++) {
        const app_pins_grant_t *grant = &panel->status.tools[t];
        if (!grant->running) {
            continue;
        }
        for (uint8_t p = 0; p < grant->npins; p++) {
            if (grant->pins[p] == (uint8_t)gpio) {
                tool = grant->tool;
                break;
            }
        }
    }
    if (tool < 0) {
        tool = gpio_fallback_tool(gpio);
    }
    if (tool < 0) {
        return;
    }
    const int scene = tool_scene((app_pin_tool_t)tool);
    if (scene < 0) {
        return; /* That tool's scene does not exist yet. */
    }
    panel->ports.scene_goto(panel->ports.ctx, scene);
}

/* Stop button slot N stops the stoppable tool at slot N; the owner refuses a tool that is
 * not running, and UART is never a slot. */
static void handle_stop(struct app_panel *panel, uint32_t slot)
{
    if (slot >= RUN_SLOTS) {
        return;
    }
    panel->ports.stop_tool(panel->ports.ctx, STOPPABLE[slot]);
}

static void handle_uart_action(struct app_panel *panel, const gsp_uart_call_event_t *call)
{
    switch (call->action) {
    case GSP_UART_ACTION_PAUSE:
        panel->paused = !panel->paused;
        break;
    case GSP_UART_ACTION_ENTER:
        send_key(panel, KEY_ENTER);
        break;
    case GSP_UART_ACTION_CTRL_C:
        send_key(panel, KEY_CTRL_C);
        break;
    case GSP_UART_ACTION_BRK:
        panel->ports.send_break(panel->ports.ctx);
        break;
    case GSP_UART_ACTION_GEAR:
        panel->wanted[MARK_SETTINGS_SHEET] = true;
        break;
    case GSP_UART_ACTION_SETTINGS_CLOSE:
        panel->wanted[MARK_SETTINGS_SHEET] = false;
        break;
    case GSP_UART_ACTION_BAUD:
    case GSP_UART_ACTION_DATA_BITS:
    case GSP_UART_ACTION_PARITY:
    case GSP_UART_ACTION_STOP_BITS:
        change_setting(panel, call->action, call->arg);
        break;
    }
}

/* Start-Stop brings the bus up or down; the strip's run marker follows the next
 * status, which this asks for at once so the tap shows immediately. */
static void i2c_startstop(struct app_panel *panel)
{
    const bool was_running = panel->status.i2c.running;
    const esp_err_t err = was_running ? panel->ports.i2c_stop(panel->ports.ctx)
                          : panel->ports.i2c_start(panel->ports.ctx);
    if (err != ESP_OK) {
        raise_alert(&panel->i2c_alert, was_running ? "Stop failed" : "Start failed");
    }
    refresh_status(panel);
}

/* Scan queues the scan worker; the hits arrive through the snapshot, and the
 * pending flag keeps the lamp and the line lit until they do. */
static void i2c_scan(struct app_panel *panel)
{
    if (!panel->status.i2c.running) {
        raise_alert(&panel->i2c_alert, "Start the bus first");
        return;
    }
    const esp_err_t err = panel->ports.i2c_scan_request(panel->ports.ctx);
    if (err == ESP_ERR_INVALID_STATE) {
        raise_alert(&panel->i2c_alert, "Already scanning");
    } else if (err != ESP_OK) {
        raise_alert(&panel->i2c_alert, "Scan refused");
    } else {
        panel->i2c_scan_pending = true;
    }
}

/* One comm-sheet transfer: the fields as they are, against the tapped address.
 * A NAK or a timeout is an error code, shown as an alert; the outcome is in the
 * record either way, and the web page shows its result code. */
static void i2c_transfer_action(struct app_panel *panel, uint8_t op)
{
    if (!panel->status.i2c.running) {
        raise_alert(&panel->i2c_alert, "Start the bus first");
        return;
    }
    if (panel->i2c_addr == 0) {
        raise_alert(&panel->i2c_alert, "Tap a device first");
        return;
    }
    const bool writes = op == APP_I2C_OP_WRITE || op == APP_I2C_OP_WRITE_REG;
    uint8_t data[I2C_DATA_MAX];
    size_t data_len = 0;
    if (writes) {
        i2c_parse_hex(panel->i2c_data, data, sizeof(data), &data_len);
        if (data_len == 0) {
            raise_alert(&panel->i2c_alert, "No bytes to write");
            return;
        }
    }
    uint8_t reg = 0;
    size_t reg_n = 0;
    i2c_parse_hex(panel->i2c_reg, &reg, 1, &reg_n); /* Empty or odd digits: register 0. */

    uint8_t out[I2C_LEN_MAX];
    app_i2c_transfer_t request = {
        .op = op,
        .addr = panel->i2c_addr,
        .reg = reg,
        .reg_width = panel->i2c_width,
        .data = writes ? data : NULL,
        .len = writes ? data_len : panel->i2c_len,
        .out = writes ? NULL : out,
        .out_cap = writes ? 0 : sizeof(out),
        .out_len = 0,
    };
    panel->i2c_out[0] = '\0';
    const esp_err_t err = panel->ports.i2c_transfer(panel->ports.ctx, &request);
    if (err != ESP_OK) {
        /* The alert keeps the pointer, so the text lives in the panel. */
        if (err == ESP_ERR_INVALID_RESPONSE) {
            snprintf(panel->i2c_alert_text, sizeof(panel->i2c_alert_text), "No ack at 0x%02X",
                     panel->i2c_addr);
        } else if (err == ESP_ERR_TIMEOUT) {
            snprintf(panel->i2c_alert_text, sizeof(panel->i2c_alert_text), "Timeout at 0x%02X",
                     panel->i2c_addr);
        } else {
            snprintf(panel->i2c_alert_text, sizeof(panel->i2c_alert_text), "Transfer failed 0x%03x",
                     (unsigned)err);
        }
        raise_alert(&panel->i2c_alert, panel->i2c_alert_text);
        return;
    }
    drop_key_alerts(&panel->i2c_alert); /* A success clears the last failure. */
    if (writes) {
        snprintf(panel->i2c_out, sizeof(panel->i2c_out), "wrote %u", (unsigned)data_len);
    } else {
        i2c_render_hex(out, request.out_len, panel->i2c_out, sizeof(panel->i2c_out));
    }
}

static void handle_i2c_action(struct app_panel *panel, const gsp_i2c_call_event_t *call)
{
    switch (call->action) {
    case GSP_I2C_ACTION_GEAR:
        panel->wanted[MARK_I2C_SETTINGS_SHEET] = true;
        break;
    case GSP_I2C_ACTION_SETTINGS_CLOSE:
        panel->wanted[MARK_I2C_SETTINGS_SHEET] = false;
        break;
    case GSP_I2C_ACTION_STARTSTOP:
        i2c_startstop(panel);
        break;
    case GSP_I2C_ACTION_SCAN:
        i2c_scan(panel);
        break;
    case GSP_I2C_ACTION_COMM:
        if (panel->i2c_addr == 0) {
            raise_alert(&panel->i2c_alert, "Tap a device first");
        } else {
            panel->wanted[MARK_I2C_COMM_SHEET] = true;
        }
        break;
    case GSP_I2C_ACTION_COMM_CLOSE:
        panel->wanted[MARK_I2C_COMM_SHEET] = false;
        break;
    case GSP_I2C_ACTION_HIT: {
        const size_t shown = panel->status.i2c.nhits < I2C_HIT_ROWS
                             ? panel->status.i2c.nhits
                             : I2C_HIT_ROWS;
        if (call->arg >= shown) {
            break; /* An empty row: no device was found there. */
        }
        /* A new target: its fields start clean, and the comm sheet opens on it. */
        panel->i2c_addr = panel->status.i2c.hits[call->arg].addr;
        panel->i2c_focus = I2C_FOCUS_DATA;
        panel->i2c_reg[0] = '\0';
        panel->i2c_data[0] = '\0';
        panel->i2c_out[0] = '\0';
        panel->wanted[MARK_I2C_COMM_SHEET] = true;
        break;
    }
    case GSP_I2C_ACTION_RATE:
        if (panel->ports.i2c_set_rate(panel->ports.ctx, call->arg) != ESP_OK) {
            raise_alert(&panel->i2c_alert, "Rate not applied");
        } else {
            refresh_status(panel); /* The sheet's mark shows the new rate at once. */
        }
        break;
    case GSP_I2C_ACTION_FOCUS:
        if (call->arg <= I2C_FOCUS_DATA) {
            panel->i2c_focus = (uint8_t)call->arg;
        }
        break;
    case GSP_I2C_ACTION_WIDTH:
        panel->i2c_width = panel->i2c_width == 8 ? 16 : 8;
        break;
    case GSP_I2C_ACTION_LEN_DN:
        if (panel->i2c_len > 1) {
            panel->i2c_len--;
        }
        break;
    case GSP_I2C_ACTION_LEN_UP:
        if (panel->i2c_len < I2C_LEN_MAX) {
            panel->i2c_len++;
        }
        break;
    case GSP_I2C_ACTION_KEY: {
        static const char DIGITS[] = "0123456789ABCDEF";
        if (call->arg > 15) {
            break;
        }
        char *const field = panel->i2c_focus == I2C_FOCUS_REG ? panel->i2c_reg : panel->i2c_data;
        const size_t max =
            panel->i2c_focus == I2C_FOCUS_REG ? I2C_REG_DIGITS : I2C_DATA_MAX * 2;
        const size_t len = strlen(field);
        if (len < max) {
            field[len] = DIGITS[call->arg];
            field[len + 1] = '\0';
        }
        break;
    }
    case GSP_I2C_ACTION_DEL: {
        char *const field = panel->i2c_focus == I2C_FOCUS_REG ? panel->i2c_reg : panel->i2c_data;
        const size_t len = strlen(field);
        if (len > 0) {
            field[len - 1] = '\0';
        }
        break;
    }
    case GSP_I2C_ACTION_CLR: {
        char *const field = panel->i2c_focus == I2C_FOCUS_REG ? panel->i2c_reg : panel->i2c_data;
        field[0] = '\0';
        break;
    }
    case GSP_I2C_ACTION_WRITE:
        i2c_transfer_action(panel, APP_I2C_OP_WRITE);
        break;
    case GSP_I2C_ACTION_READ:
        i2c_transfer_action(panel, APP_I2C_OP_READ);
        break;
    case GSP_I2C_ACTION_WRITE_REG:
        i2c_transfer_action(panel, APP_I2C_OP_WRITE_REG);
        break;
    case GSP_I2C_ACTION_READ_REG:
        i2c_transfer_action(panel, APP_I2C_OP_READ_REG);
        break;
    }
}

/* ---- SPI scene handlers ---- */

/* Start-Stop brings the bus up or down; the strip's run marker follows the next
 * status, which this asks for at once so the tap shows immediately. */
static void spi_startstop(struct app_panel *panel)
{
    const bool was_running = panel->status.spi.running;
    const esp_err_t err =
        was_running ? panel->ports.spi_stop(panel->ports.ctx) : panel->ports.spi_start(panel->ports.ctx);
    if (err != ESP_OK) {
        raise_alert(&panel->spi_alert, was_running ? "Stop failed" : "Start failed");
    }
    refresh_status(panel);
}

/* The ID soft key: one JEDEC read. The ID label follows the snapshot; the
 * result line carries the outcome of this read. */
static void spi_jedec_action(struct app_panel *panel)
{
    if (!panel->status.spi.running) {
        raise_alert(&panel->spi_alert, "Start the bus first");
        return;
    }
    uint8_t id[3] = { 0 };
    const esp_err_t err = panel->ports.spi_jedec(panel->ports.ctx, id);
    if (err != ESP_OK) {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "ID read failed 0x%03x",
                 (unsigned)err);
        raise_alert(&panel->spi_alert, panel->spi_alert_text);
        return;
    }
    drop_key_alerts(&panel->spi_alert); /* A success clears the last failure. */
    snprintf(panel->spi_result, sizeof(panel->spi_result), "ID: %02X %02X %02X", id[0], id[1],
             id[2]);
    refresh_status(panel); /* The ID label picks the read up at once. */
}

/* The soft keys that open the op sheet choose what Run does; a chip-erase
 * armed in an earlier visit is disarmed with it. */
static void spi_open_sheet(struct app_panel *panel, uint8_t mode)
{
    panel->spi_mode = mode;
    /* The form starts clean: stale data must not be programmed again by a
     * later open of the sheet, so the data field empties with it. The address
     * and the length stepper stay, as the operator works one spot at a time. */
    panel->spi_data[0] = '\0';
    panel->spi_out[0] = '\0';
    panel->spi_chip_armed = false;
    panel->wanted[MARK_SPI_OP_SHEET] = true;
}

/* The address field's hex digits as a 24-bit address; digits stop at the first
 * invalid one, as the register field's do. An empty field is address 0. */
static uint32_t spi_parse_addr(const char *hex)
{
    uint32_t addr = 0;
    for (size_t i = 0; i < SPI_ADDR_DIGITS; i++) {
        const int digit = hex_val(hex[i]);
        if (digit < 0) {
            break;
        }
        addr = (addr << 4) | (uint32_t)digit;
    }
    return addr;
}

/* An op failure: an alert with its code, shown in place of the result line. */
static void spi_op_failed(struct app_panel *panel, esp_err_t err, uint32_t addr)
{
    if (err == ESP_ERR_INVALID_STATE) {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Bus is down");
    } else if (err == ESP_ERR_TIMEOUT) {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Flash busy at 0x%06X",
                 (unsigned)addr);
    } else {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Op failed 0x%03x",
                 (unsigned)err);
    }
    raise_alert(&panel->spi_alert, panel->spi_alert_text);
}

/* One op-sheet run: the fields as they are, in the mode the sheet opened in.
 * A driver error is an alert; the outcome is in the record either way, and the
 * web page shows its result code. */
static void spi_run_action(struct app_panel *panel)
{
    if (!panel->status.spi.running) {
        raise_alert(&panel->spi_alert, "Start the bus first");
        return;
    }
    const uint32_t addr = spi_parse_addr(panel->spi_addr);
    panel->spi_out[0] = '\0';
    if (panel->spi_mode == SPI_OP_READ) {
        uint8_t out[SPI_LEN_MAX];
        size_t len = 0;
        /* The length stepper sets how many bytes a read asks for; the service
         * reads exactly that many or fails, as the I2C read does. */
        const esp_err_t err =
            panel->ports.spi_read(panel->ports.ctx, addr, out, panel->spi_len, &len);
        if (err != ESP_OK) {
            spi_op_failed(panel, err, addr);
            return;
        }
        char hex[SPI_OUT_SIZE];
        i2c_render_hex(out, len, hex, sizeof(hex));
        snprintf(panel->spi_result, sizeof(panel->spi_result), "read 0x%06X: %s",
                 (unsigned)addr, hex);
        snprintf(panel->spi_out, sizeof(panel->spi_out), "%s", hex);
    } else if (panel->spi_mode == SPI_OP_WRITE) {
        uint8_t data[SPI_DATA_MAX];
        size_t len = 0;
        i2c_parse_hex(panel->spi_data, data, sizeof(data), &len);
        if (len == 0) {
            raise_alert(&panel->spi_alert, "No bytes to write");
            return;
        }
        const esp_err_t err = panel->ports.spi_program(panel->ports.ctx, addr, data, len);
        if (err != ESP_OK) {
            spi_op_failed(panel, err, addr);
            return;
        }
        drop_key_alerts(&panel->spi_alert);
        snprintf(panel->spi_result, sizeof(panel->spi_result), "wrote %u bytes at 0x%06X",
                 (unsigned)len, (unsigned)addr);
        snprintf(panel->spi_out, sizeof(panel->spi_out), "wrote %u bytes", (unsigned)len);
    } else { /* SPI_OP_ERASE: one sector, the service rounds the address down. */
        const uint32_t sector = addr & ~0xFFFu;
        const esp_err_t err = panel->ports.spi_erase_sector(panel->ports.ctx, addr);
        if (err != ESP_OK) {
            spi_op_failed(panel, err, sector);
            return;
        }
        drop_key_alerts(&panel->spi_alert);
        snprintf(panel->spi_result, sizeof(panel->spi_result), "sector 0x%06X erased",
                 (unsigned)sector);
        snprintf(panel->spi_out, sizeof(panel->spi_out), "sector 0x%06X erased",
                 (unsigned)sector);
    }
}

/* Erase-chip is the op sheet's destructive key and needs a confirmation: the
 * first tap arms it and says so, the second one queues it; a mode change, a
 * sheet close or any other opening disarms it. The queueing port returns at
 * once — the erase runs on the owner's task — and the result line says so until
 * the next status resolves it, which for a whole chip can take minutes. */
static void spi_chip_action(struct app_panel *panel)
{
    if (!panel->status.spi.running) {
        raise_alert(&panel->spi_alert, "Start the bus first");
        return;
    }
    if (panel->spi_erase_pending) {
        raise_alert(&panel->spi_alert, "Already erasing");
        return;
    }
    if (!panel->spi_chip_armed) {
        panel->spi_chip_armed = true;
        snprintf(panel->spi_out, sizeof(panel->spi_out), "Tap Chip again to erase all");
        return;
    }
    panel->spi_chip_armed = false;
    const esp_err_t err = panel->ports.spi_erase_chip(panel->ports.ctx, true);
    if (err != ESP_OK) {
        snprintf(panel->spi_alert_text, sizeof(panel->spi_alert_text), "Erase failed 0x%03x",
                 (unsigned)err);
        raise_alert(&panel->spi_alert, panel->spi_alert_text);
        return;
    }
    panel->spi_erase_pending = true;
    drop_key_alerts(&panel->spi_alert);
    snprintf(panel->spi_result, sizeof(panel->spi_result), "Erasing...");
    snprintf(panel->spi_out, sizeof(panel->spi_out), "Erasing...");
}

static void handle_spi_action(struct app_panel *panel, const gsp_spi_call_event_t *call)
{
    switch (call->action) {
    case GSP_SPI_ACTION_GEAR:
        panel->wanted[MARK_SPI_SETTINGS_SHEET] = true;
        break;
    case GSP_SPI_ACTION_SETTINGS_CLOSE:
        panel->wanted[MARK_SPI_SETTINGS_SHEET] = false;
        break;
    case GSP_SPI_ACTION_STARTSTOP:
        spi_startstop(panel);
        break;
    case GSP_SPI_ACTION_JEDEC:
        spi_jedec_action(panel);
        break;
    case GSP_SPI_ACTION_READ:
        spi_open_sheet(panel, SPI_OP_READ);
        break;
    case GSP_SPI_ACTION_WRITE:
        spi_open_sheet(panel, SPI_OP_WRITE);
        break;
    case GSP_SPI_ACTION_ERASE:
        spi_open_sheet(panel, SPI_OP_ERASE);
        break;
    case GSP_SPI_ACTION_RUN:
        spi_run_action(panel);
        break;
    case GSP_SPI_ACTION_CHIP:
        spi_chip_action(panel);
        break;
    case GSP_SPI_ACTION_OP_CLOSE:
        panel->spi_chip_armed = false;
        panel->wanted[MARK_SPI_OP_SHEET] = false;
        break;
    case GSP_SPI_ACTION_FOCUS:
        if (call->arg <= SPI_FOCUS_DATA) {
            panel->spi_focus = (uint8_t)call->arg;
        }
        break;
    case GSP_SPI_ACTION_LEN_DN:
        if (panel->spi_len > 1) {
            panel->spi_len--;
        }
        break;
    case GSP_SPI_ACTION_LEN_UP:
        if (panel->spi_len < SPI_LEN_MAX) {
            panel->spi_len++;
        }
        break;
    case GSP_SPI_ACTION_KEY: {
        static const char DIGITS[] = "0123456789ABCDEF";
        if (call->arg > 15) {
            break;
        }
        char *const field =
            panel->spi_focus == SPI_FOCUS_ADDR ? panel->spi_addr : panel->spi_data;
        const size_t max =
            panel->spi_focus == SPI_FOCUS_ADDR ? SPI_ADDR_DIGITS : SPI_DATA_MAX * 2;
        const size_t len = strlen(field);
        if (len < max) {
            field[len] = DIGITS[call->arg];
            field[len + 1] = '\0';
        }
        break;
    }
    case GSP_SPI_ACTION_DEL: {
        char *const field =
            panel->spi_focus == SPI_FOCUS_ADDR ? panel->spi_addr : panel->spi_data;
        const size_t len = strlen(field);
        if (len > 0) {
            field[len - 1] = '\0';
        }
        break;
    }
    case GSP_SPI_ACTION_CLR: {
        char *const field =
            panel->spi_focus == SPI_FOCUS_ADDR ? panel->spi_addr : panel->spi_data;
        field[0] = '\0';
        break;
    }
    case GSP_SPI_ACTION_CLOCK:
        if (panel->ports.spi_set_clock(panel->ports.ctx, call->arg) != ESP_OK) {
            raise_alert(&panel->spi_alert, "Clock not applied");
        } else {
            refresh_status(panel); /* The strip and the marks show the clock at once. */
        }
        break;
    }
}

/* ---- ADC scene handlers ---- */

/* Start-Stop brings the voltmeter up or down. Against a running SPI the start
 * succeeds degraded (the optional pins are simply not granted), so a failure
 * here is a real one; the strip's run marker follows the next status, which
 * this asks for at once so the tap shows immediately. */
static void adc_startstop(struct app_panel *panel)
{
    const bool was_running = panel->status.adc.running;
    const esp_err_t err =
        was_running ? panel->ports.adc_stop(panel->ports.ctx)
        : panel->ports.adc_start(panel->ports.ctx);
    if (err != ESP_OK) {
        raise_alert(&panel->adc_alert, was_running ? "Stop failed" : "Start failed");
    }
    refresh_status(panel);
}

/* The Hold soft key freezes or releases every enabled channel at once; a row
 * tap toggles a single channel (handle_adc_action's HOLD case). */
static void adc_hold_all(struct app_panel *panel)
{
    const app_adc_state_t *adc = &panel->status.adc;
    bool any = false;
    bool all = true;
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        if (!adc->ch[ch].enabled) {
            continue;
        }
        any = true;
        all = all && adc->ch[ch].hold;
    }
    if (!any) {
        raise_alert(&panel->adc_alert, "No channel enabled");
        return;
    }
    const bool on = !all;
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        if (adc->ch[ch].enabled) {
            panel->ports.adc_set_hold(panel->ports.ctx, ch, on);
        }
    }
    refresh_status(panel);
}

/* The Capture soft key arms or stops. Arming reserves the PSRAM window, so a
 * failure that is not "already" is reported; the state line follows the
 * snapshot either way. */
static void adc_capture_action(struct app_panel *panel)
{
    const app_adc_state_t *adc = &panel->status.adc;
    if (!adc->running) {
        raise_alert(&panel->adc_alert, "Start the tool first");
        return;
    }
    if (adc->capture_state == APP_ADC_CAPTURE_ARMED ||
            adc->capture_state == APP_ADC_CAPTURE_CAPTURING) {
        const esp_err_t err = panel->ports.adc_capture_stop(panel->ports.ctx);
        if (err != ESP_OK) {
            raise_alert(&panel->adc_alert, "Stop failed");
        }
    } else {
        const esp_err_t err = panel->ports.adc_capture_arm(panel->ports.ctx);
        if (err == ESP_ERR_NO_MEM) {
            raise_alert(&panel->adc_alert, "No memory for capture");
        } else if (err != ESP_OK) {
            raise_alert(&panel->adc_alert, "Capture refused");
        }
    }
    refresh_status(panel);
}

static void handle_adc_action(struct app_panel *panel, const gsp_adc_call_event_t *call)
{
    switch (call->action) {
    case GSP_ADC_ACTION_GEAR:
        panel->wanted[MARK_ADC_SETTINGS_SHEET] = true;
        break;
    case GSP_ADC_ACTION_SETTINGS_CLOSE:
        panel->wanted[MARK_ADC_SETTINGS_SHEET] = false;
        break;
    case GSP_ADC_ACTION_STARTSTOP:
        adc_startstop(panel);
        break;
    case GSP_ADC_ACTION_HOLD_ALL:
        adc_hold_all(panel);
        break;
    case GSP_ADC_ACTION_CAPTURE:
        adc_capture_action(panel);
        break;
    case GSP_ADC_ACTION_HOLD:
        /* A row tap: hold toggles only an enabled channel, so a tap on an "off"
         * row does nothing rather than freezing a value nobody sees. */
        if (call->arg < APP_ADC_CHANNEL_COUNT && panel->status.adc.ch[call->arg].enabled) {
            panel->ports.adc_set_hold(panel->ports.ctx, (uint8_t)call->arg,
                                      !panel->status.adc.ch[call->arg].hold);
            refresh_status(panel); /* The row shows the HOLD flag at once. */
        }
        break;
    case GSP_ADC_ACTION_RATE:
        if (panel->ports.adc_set_rate(panel->ports.ctx, call->arg) != ESP_OK) {
            raise_alert(&panel->adc_alert, "Rate not applied");
        } else {
            refresh_status(panel); /* The sheet's mark shows the new rate at once. */
        }
        break;
    case GSP_ADC_ACTION_AVERAGING:
        if (panel->ports.adc_set_averaging(panel->ports.ctx, (uint8_t)call->arg) != ESP_OK) {
            raise_alert(&panel->adc_alert, "Averaging not applied");
        } else {
            refresh_status(panel); /* The sheet's mark shows the new mode at once. */
        }
        break;
    case GSP_ADC_ACTION_ENABLE:
        /* The optional-channel toggles: CH2 (GPIO48) and CH3 (GPIO53), which
         * the SPI tool takes when it runs. */
        if (call->arg < APP_ADC_CHANNEL_COUNT) {
            const bool on = !panel->status.adc.ch[call->arg].enabled;
            if (panel->ports.adc_set_channel_enabled(panel->ports.ctx, (uint8_t)call->arg,
                                                     on) != ESP_OK) {
                raise_alert(&panel->adc_alert, "Channel not applied");
            } else {
                refresh_status(panel); /* The row and the sheet's mark follow at once. */
            }
        }
        break;
    }
}

/* ---- Signal scene handlers ---- */

/* Start-Stop brings the output up or down. The {38} grant is exclusive and never
 * degraded, so a failure here is a real one; the strip's run marker follows the
 * next status, which this asks for at once so the tap shows immediately. */
static void signal_startstop(struct app_panel *panel)
{
    const bool was_running = panel->status.sig.running;
    const esp_err_t err =
        was_running ? panel->ports.signal_stop(panel->ports.ctx)
        : panel->ports.signal_start(panel->ports.ctx);
    if (err != ESP_OK) {
        raise_alert(&panel->signal_alert, was_running ? "Stop failed" : "Start failed");
    }
    refresh_status(panel);
}

/* The Mode soft key cycles PWM -> FREQ -> RMT -> PWM. The service stops the
 * previous mode's output first (the pinned rule) and records the change; the
 * rows show the new mode at once. */
static void signal_mode_cycle(struct app_panel *panel)
{
    app_sig_mode_t next;
    switch (panel->status.sig.mode) {
    case APP_SIG_MODE_PWM:
        next = APP_SIG_MODE_FREQ;
        break;
    case APP_SIG_MODE_FREQ:
        next = APP_SIG_MODE_RMT;
        break;
    default:
        next = APP_SIG_MODE_PWM;
        break;
    }
    if (panel->ports.signal_set_mode(panel->ports.ctx, next) != ESP_OK) {
        raise_alert(&panel->signal_alert, "Mode not applied");
    }
    refresh_status(panel);
}

/* The F-/F+ keys step the frequency by a tenth of itself (at least 1 Hz),
 * clamped to the 1 Hz..100 kHz bounds; the duty rides along unchanged. The
 * service applies the new pair live while PWM mode runs. */
static void signal_freq_adjust(struct app_panel *panel, int dir)
{
    const app_signal_state_t *sig = &panel->status.sig;
    uint32_t step = sig->freq_hz / 10;
    if (step == 0) {
        step = 1;
    }
    uint32_t next;
    if (dir > 0) {
        next = sig->freq_hz + step;
        if (next > APP_SIG_FREQ_MAX_HZ || next < sig->freq_hz) {
            next = APP_SIG_FREQ_MAX_HZ; /* Saturate at the top bound. */
        }
    } else {
        next = sig->freq_hz > step ? sig->freq_hz - step : APP_SIG_FREQ_MIN_HZ;
    }
    if (panel->ports.signal_pwm_set(panel->ports.ctx, next, sig->duty_millipct) != ESP_OK) {
        raise_alert(&panel->signal_alert, "Frequency not applied");
    } else {
        refresh_status(panel);
    }
}

/* The D-/D+ keys step the duty by 5 %, clamped to 0..100 %; the frequency rides
 * along. */
static void signal_duty_adjust(struct app_panel *panel, int dir)
{
    const app_signal_state_t *sig = &panel->status.sig;
    int32_t next = (int32_t)sig->duty_millipct +
                   (dir > 0 ? SIG_DUTY_STEP_MILLIPCT : -(int32_t)SIG_DUTY_STEP_MILLIPCT);
    if (next < 0) {
        next = 0;
    } else if (next > (int32_t)APP_SIG_DUTY_MAX_MILLIPCT) {
        next = (int32_t)APP_SIG_DUTY_MAX_MILLIPCT;
    }
    if (panel->ports.signal_pwm_set(panel->ports.ctx, sig->freq_hz, (uint32_t)next) != ESP_OK) {
        raise_alert(&panel->signal_alert, "Duty not applied");
    } else {
        refresh_status(panel);
    }
}

static void handle_signal_action(struct app_panel *panel, const gsp_pwm_call_event_t *call)
{
    switch (call->action) {
    case GSP_PWM_ACTION_GEAR:
        panel->wanted[MARK_PWM_SETTINGS_SHEET] = true;
        break;
    case GSP_PWM_ACTION_SETTINGS_CLOSE:
        panel->wanted[MARK_PWM_SETTINGS_SHEET] = false;
        break;
    case GSP_PWM_ACTION_STARTSTOP:
        signal_startstop(panel);
        break;
    case GSP_PWM_ACTION_MODE:
        signal_mode_cycle(panel);
        break;
    case GSP_PWM_ACTION_MODE_SET:
        /* A mode row tap: select that mode directly. */
        if (call->arg <= (uint32_t)APP_SIG_MODE_RMT) {
            if (panel->ports.signal_set_mode(panel->ports.ctx,
                                             (app_sig_mode_t)call->arg) != ESP_OK) {
                raise_alert(&panel->signal_alert, "Mode not applied");
            }
            refresh_status(panel); /* The rows show the new mode at once. */
        }
        break;
    case GSP_PWM_ACTION_FREQ_DOWN:
        signal_freq_adjust(panel, -1);
        break;
    case GSP_PWM_ACTION_FREQ_UP:
        signal_freq_adjust(panel, +1);
        break;
    case GSP_PWM_ACTION_DUTY_DOWN:
        signal_duty_adjust(panel, -1);
        break;
    case GSP_PWM_ACTION_DUTY_UP:
        signal_duty_adjust(panel, +1);
        break;
    case GSP_PWM_ACTION_FREQ_PRESET:
    case GSP_PWM_ACTION_DUTY_PRESET: {
        /* The sheet's presets: one side of the pair is the arg, the other side
         * rides along from the snapshot. */
        const app_signal_state_t *sig = &panel->status.sig;
        const uint32_t freq =
            call->action == GSP_PWM_ACTION_FREQ_PRESET ? call->arg : sig->freq_hz;
        const uint32_t duty =
            call->action == GSP_PWM_ACTION_FREQ_PRESET ? sig->duty_millipct : call->arg;
        if (panel->ports.signal_pwm_set(panel->ports.ctx, freq, duty) != ESP_OK) {
            raise_alert(&panel->signal_alert, "Setting not applied");
        } else {
            refresh_status(panel); /* The sheet's marks show the new value at once. */
        }
        break;
    }
    }
}

static void handle_system_action(struct app_panel *panel, const gsp_system_call_event_t *call)
{
    switch (call->action) {
    case GSP_SYSTEM_ACTION_GEAR:
        break; /* The system scene has no settings sheet. */
    case GSP_SYSTEM_ACTION_PIN:
        handle_pin_tap(panel, call->arg);
        break;
    case GSP_SYSTEM_ACTION_STOP:
        handle_stop(panel, call->arg);
        break;
    case GSP_SYSTEM_ACTION_STEP:
        panel->page_step = !panel->page_step;
        refresh_status(panel);
        break;
    case GSP_SYSTEM_ACTION_RETRY:
        press_net_button(panel, panel->ports.retry_wifi);
        break;
    case GSP_SYSTEM_ACTION_USE_OWN:
        press_net_button(panel, panel->ports.use_own_network);
        break;
    }
}

static void handle_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    (void)ui;
    struct app_panel *panel = ctx;
    if (event->type == ESP_GSP_EVENT_SCENE_CHANGED) {
        panel->scene = event->scene_id;
        panel->status.scene = event->scene_id;
        if (panel->scene != APP_PANEL_SCENE_UART) {
            drop_key_alerts(&panel->output_alert); /* Not news while off the terminal. */
        }
        if (panel->scene != APP_PANEL_SCENE_I2C) {
            drop_key_alerts(&panel->i2c_alert); /* Not news while off the I2C view. */
        }
        if (panel->scene != APP_PANEL_SCENE_SPI) {
            drop_key_alerts(&panel->spi_alert); /* Not news while off the SPI view. */
        }
        if (panel->scene != APP_PANEL_SCENE_ADC) {
            drop_key_alerts(&panel->adc_alert); /* Not news while off the ADC view. */
        }
        if (panel->scene != APP_PANEL_SCENE_PWM) {
            drop_key_alerts(&panel->signal_alert); /* Not news while off the signal view. */
        }
        panel->ports.scene_changed(panel->ports.ctx, event->scene_id);
        refresh_status(panel); /* The connection details are fetched and forgotten here. */
        resync_all(panel);
        update_ui(panel);
        return;
    }
    if (event->type != ESP_GSP_EVENT_CALL) {
        return;
    }
    gsp_uart_call_event_t uart_call;
    if (gsp_uart_event_decode_call(event, &uart_call)) {
        handle_uart_action(panel, &uart_call);
        update_ui(panel);
        return;
    }
    gsp_i2c_call_event_t i2c_call;
    if (gsp_i2c_event_decode_call(event, &i2c_call)) {
        handle_i2c_action(panel, &i2c_call);
        update_ui(panel);
        return;
    }
    gsp_spi_call_event_t spi_call;
    if (gsp_spi_event_decode_call(event, &spi_call)) {
        handle_spi_action(panel, &spi_call);
        update_ui(panel);
        return;
    }
    gsp_adc_call_event_t adc_call;
    if (gsp_adc_event_decode_call(event, &adc_call)) {
        handle_adc_action(panel, &adc_call);
        update_ui(panel);
        return;
    }
    gsp_pwm_call_event_t pwm_call;
    if (gsp_pwm_event_decode_call(event, &pwm_call)) {
        handle_signal_action(panel, &pwm_call);
        update_ui(panel);
        return;
    }
    gsp_system_call_event_t system_call;
    if (gsp_system_event_decode_call(event, &system_call)) {
        handle_system_action(panel, &system_call);
        update_ui(panel);
    }
}

static void free_panel(struct app_panel *panel)
{
    app_text_destroy(&panel->text);
    wipe(panel, sizeof(*panel));
    free(panel);
}

/* Hands a button event to the UI loop. Callable from any task and prompt: the event is
 * queued and applied on the panel's next tick. Only actionable events are accepted:
 * ESP_GSP_ERR_INVALID_ARG for a NULL panel or an event with no action, and
 * ESP_GSP_ERR_INVALID_STATE when the ring is full (the UI loop has stalled for more than
 * BUTTON_SLOTS ticks), in which case the event is dropped rather than blocking the caller. */
esp_gsp_err_t app_panel_post_button(app_panel_handle_t handle, app_chrome_event_t event)
{
    struct app_panel *panel = handle;
    if (!panel || (event != APP_CHROME_TOGGLE && event != APP_CHROME_UART_HOME)) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    const unsigned write = atomic_load_explicit(&panel->button_write, memory_order_relaxed);
    const unsigned read = atomic_load_explicit(&panel->button_read, memory_order_acquire);
    if (write - read >= BUTTON_SLOTS) {
        return ESP_GSP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&panel->button_slots[write & (BUTTON_SLOTS - 1)], (int)event + 1,
                          memory_order_relaxed);
    atomic_store_explicit(&panel->button_write, write + 1, memory_order_release);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_panel_create(esp_gsp_handle_t ui, const app_panel_ports_t *ports,
                               app_panel_handle_t *out)
{
    if (!out) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!ui || !ports || !ports->record || !ports->status || !ports->send || !ports->apply ||
            !ports->send_break || !ports->retry_wifi || !ports->use_own_network || !ports->qr ||
            !ports->scene_goto || !ports->scene_changed || !ports->stop_tool ||
            !ports->i2c_start || !ports->i2c_stop || !ports->i2c_scan_request ||
            !ports->i2c_set_rate || !ports->i2c_transfer || !ports->spi_start ||
            !ports->spi_stop || !ports->spi_jedec || !ports->spi_set_clock ||
            !ports->spi_read || !ports->spi_program || !ports->spi_erase_sector ||
            !ports->spi_erase_chip || !ports->adc_start || !ports->adc_stop ||
            !ports->adc_set_rate || !ports->adc_set_averaging || !ports->adc_set_channel_enabled ||
            !ports->adc_set_hold || !ports->adc_capture_arm || !ports->adc_capture_stop ||
            !ports->signal_start || !ports->signal_stop || !ports->signal_set_mode ||
            !ports->signal_pwm_set) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_panel *panel = calloc(1, sizeof(*panel));
    if (!panel) {
        return ESP_GSP_ERR_NO_MEM;
    }
    panel->ui = ui;
    panel->ports = *ports;
    panel->scene = APP_PANEL_SCENE_UART;
    panel->i2c_width = 8;
    panel->i2c_len = 1;
    panel->i2c_focus = I2C_FOCUS_NONE;
    panel->spi_len = 16; /* The op sheet's default read/write length. */
    panel->spi_focus = SPI_FOCUS_NONE;
    snprintf(panel->spi_addr, sizeof(panel->spi_addr), "000000");
    for (int i = 0; i < CELLS_COUNT; i++) {
        panel->cells[i].color = COLOR_UNKNOWN;
    }
    atomic_init(&panel->qr_state, QR_IDLE);
    atomic_init(&panel->button_write, 0u);
    atomic_init(&panel->button_read, 0u);
    for (size_t i = 0; i < BUTTON_SLOTS; i++) {
        atomic_init(&panel->button_slots[i], 0);
    }
    if (app_text_create(COLS, ROWS, &panel->text) != ESP_OK) {
        free_panel(panel);
        return ESP_GSP_ERR_NO_MEM;
    }
    /* Nothing is shown from here: from now on the UI loop owns the state, and its
     * first tick fills the screen. */
    const esp_gsp_err_t err = esp_gsp_on_event(ui, handle_event, panel);
    if (err != ESP_GSP_OK) {
        free_panel(panel);
        return err;
    }
    void *timer = esp_gsp_timer_create(ui, TICK_MS, tick, panel);
    if (!timer) {
        /* An event may still be on its way to handle_event(), so the memory is
         * freed only if the callback is known to be gone. */
        if (esp_gsp_on_event(ui, NULL, NULL) == ESP_GSP_OK &&
                esp_gsp_flush(ui, FLUSH_TIMEOUT_MS) == ESP_GSP_OK) {
            free_panel(panel);
        }
        return ESP_GSP_ERR_NO_MEM;
    }
    panel->timer = timer;
    *out = panel;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_panel_destroy(app_panel_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_panel *panel = *handle;
    if (!panel) {
        return ESP_GSP_OK;
    }
    /* Each step can be repeated by a later call. */
    esp_gsp_err_t err = esp_gsp_on_event(panel->ui, NULL, NULL);
    if (err == ESP_GSP_OK && panel->timer) {
        err = esp_gsp_timer_delete(panel->ui, panel->timer);
        if (err == ESP_GSP_OK) {
            panel->timer = NULL;
        }
    }
    if (err == ESP_GSP_OK) {
        err = esp_gsp_flush(panel->ui, FLUSH_TIMEOUT_MS); /* Waits for running callbacks. */
    }
    if (err != ESP_GSP_OK) {
        return err;
    }
    if (atomic_load(&panel->qr_state) == QR_BUSY) {
        return ESP_GSP_ERR_INVALID_STATE; /* GSP will still call qr_completed(). */
    }
    free_panel(panel);
    *handle = NULL;
    return ESP_GSP_OK;
}
