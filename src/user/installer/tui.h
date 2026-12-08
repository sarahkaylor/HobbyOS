#ifndef HOBBYOS_INSTALLER_TUI_H
#define HOBBYOS_INSTALLER_TUI_H

#include <stddef.h>
#include <stdint.h>
#include "install_engine.h"

/* Action return codes from TUI widgets. */
#define TUI_ACT_NEXT    1
#define TUI_ACT_BACK   -1
#define TUI_ACT_CANCEL -2
#define TUI_ACT_RESCAN -3
#define TUI_ACT_CUSTOM -4

/* Color pair IDs (Debian d-i / Void / FreeBSD bsdinstall inspired). */
#define TUI_PAIR_BACKDROP  1
#define TUI_PAIR_BANNER    2
#define TUI_PAIR_PANEL     3
#define TUI_PAIR_TITLE     4
#define TUI_PAIR_SELECT    5
#define TUI_PAIR_FIELD     6
#define TUI_PAIR_SHADOW    7
#define TUI_PAIR_FOOTER    8
#define TUI_PAIR_WARN      9
#define TUI_PAIR_WARN_BTN 10
#define TUI_PAIR_OK       11
#define TUI_PAIR_MUTED    12
#define TUI_PAIR_PROGRESS 13
#define TUI_PAIR_ACCENT   14

void tui_init(void);
void tui_shutdown(void);
int  tui_has_color(void);
void tui_set_arch(const char *arch);

/* Persistent top banner & bottom keybinding bar. */
void tui_draw_chrome(int step, int total_steps, const char *step_title,
                     const char *arch_label, const char *footer_hint);

/* Draw a shadowed dialog box centered or at explicit coordinates. */
void tui_draw_panel(int y, int x, int h, int w, const char *title, int warn_style);

/* Modals. */
void tui_help_modal(const char *title, const char *body);
void tui_message_modal(const char *title, const char *body, int is_error);

/* ---- Menu widget -------------------------------------------------------- */
typedef struct tui_menu_item {
  const char *label;
  const char *desc;
  int disabled;
} tui_menu_item_t;

/* Returns index [0..count-1] on Enter, or TUI_ACT_BACK / TUI_ACT_CANCEL. */
int tui_menu(int step, int total, const char *step_title, const char *box_title,
             const char *subtitle, const tui_menu_item_t *items, int count,
             int *selected, int allow_back, const char *help_text);

/* ---- Form widget -------------------------------------------------------- */
typedef enum tui_field_kind {
  TUI_FIELD_TEXT = 0,
  TUI_FIELD_PASSWORD = 1,
  TUI_FIELD_TOGGLE = 2,
  TUI_FIELD_CHOICE = 3,
  TUI_FIELD_NUMBER = 4
} tui_field_kind_t;

typedef struct tui_form_field {
  const char *label;
  tui_field_kind_t kind;
  char *buf;
  size_t buf_sz;
  int *toggle_val;
  const char **choices;
  int choice_count;
  int *choice_idx;
  int disabled;
} tui_form_field_t;

/* Returns TUI_ACT_NEXT or TUI_ACT_BACK. */
int tui_form(int step, int total, const char *step_title, const char *box_title,
             const char *subtitle, tui_form_field_t *fields, int count,
             const char *next_label, const char *back_label,
             const char *help_text);

/* ---- Disk picker widget ------------------------------------------------- */
/* Returns TUI_ACT_NEXT (with *selected_idx set to a valid writable non-boot
 * disk), TUI_ACT_RESCAN, or TUI_ACT_BACK. */
int tui_disk_picker(int step, int total, const char *step_title,
                    const install_disk_info_t *disks, int disk_count,
                    int *selected_idx, const char *help_text);

/* ---- Partition editor widget -------------------------------------------- */
/* Returns TUI_ACT_NEXT or TUI_ACT_BACK. */
int tui_partition_editor(int step, int total, const char *step_title,
                         uint64_t disk_mb, install_config_t *cfg,
                         int *guided_mode, const char *help_text);

/* ---- Destructive confirmation modal ------------------------------------- */
/* Requires explicit typed "YES". Returns 1 if confirmed, 0 if Back/Cancel. */
int tui_confirm_destructive(int step, int total, const char *step_title,
                            const char *box_title, const char **summary_lines,
                            int line_count, const char *target_dev,
                            const char *help_text);

/* ---- Live install progress view ----------------------------------------- */
#define TUI_PROG_MAX_PHASES 8
#define TUI_PROG_MAX_LOGS   12
#define TUI_PROG_LOG_LEN    96

typedef struct tui_progress_state {
  int pct;
  char current_phase[48];
  char detail[96];
  const char *phases[TUI_PROG_MAX_PHASES];
  int phase_count;
  int phase_done[TUI_PROG_MAX_PHASES];
  int active_phase;
  char logs[TUI_PROG_MAX_LOGS][TUI_PROG_LOG_LEN];
  int log_count;
} tui_progress_state_t;

void tui_progress_init(tui_progress_state_t *st, const char **phases, int count);
void tui_progress_update(tui_progress_state_t *st, int pct, const char *phase,
                         const char *detail);
void tui_progress_draw(const tui_progress_state_t *st, int step, int total,
                       const char *step_title, const char *target_dev);

/* ---- Text summary + action buttons -------------------------------------- */
int tui_summary_view(int step, int total, const char *step_title,
                     const char *box_title, const char **lines, int line_count,
                     const char **buttons, int btn_count, int *btn_sel,
                     int is_success_badge, const char *help_text);

#endif /* HOBBYOS_INSTALLER_TUI_H */
