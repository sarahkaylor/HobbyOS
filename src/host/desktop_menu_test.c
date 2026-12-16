/* Host unit tests for the Apps menu ordering + display labels (desktop.c).
 *
 * Exercises menu_apps_first() / menu_display_name() directly, and load_menu()
 * end-to-end through the compat mock read_dir override, mirroring the three
 * menus the real suites see: the full desktop disk, desktop_test's two-file
 * menu, and apps_test's all-ten-apps mock.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../user_include/libc.h"

extern char menu_items[256][16];
extern int num_menu_items;
extern void menu_apps_first(void);
extern void menu_display_name(const char *raw, char *out, int max);
extern void load_menu(void);
extern char menu_in_games[256];
extern char menu_in_apps[256];
extern void launcher_path_for(char *out, int max, const char *name, int in_games);
extern void launcher_path_for_dir(char *out, int max, const char *dir, const char *name);

/* compat.c mock read_dir override (same pattern as apps_suite_test.c). */
extern int  mock_read_dir_count;
extern char mock_read_dir_names[40][32];
void mock_read_dir_reset(void);

static int fails = 0, checks = 0;

static void check(int cond, const char *msg) {
  checks++;
  if (cond) printf("  PASS: %s\n", msg);
  else { printf("  FAIL: %s\n", msg); fails++; }
}

static void set_menu(const char *const *names, int n) {
  num_menu_items = n;
  for (int i = 0; i < n; i++) {
    int k = 0;
    while (names[i][k] && k < 15) { menu_items[i][k] = names[i][k]; k++; }
    menu_items[i][k] = '\0';
  }
}

static int menu_is(const char *const *names, int n) {
  if (num_menu_items != n) return 0;
  for (int i = 0; i < n; i++)
    if (strcmp(menu_items[i], names[i]) != 0) return 0;
  return 1;
}

int main(void) {
  printf("[TEST] desktop menu ordering (Apps pinned first)\n");

  /* 1) Mixed list: apps and games scattered among other files -> apps
   *    first, then the games; every tier keeps its relative read_dir order.
   *    CONSOLE.BIN (the terminal) is pinned first, ahead of the other apps. */
  {
    const char *in[] = {
      "SHTEST.BIN", "CALC.BIN", "EDITOR.BIN", "MILLIPED.BIN", "FILES.BIN",
      "CLOCK.BIN", "TEST.TXT", "SYSMON.BIN", "CONSOLE.BIN", "HEX.BIN",
      "TASKS.BIN", "PONG.BIN", "FIND.BIN", "NOTES.TXT", "DIFF.BIN",
      "NOTES.BIN", "UNIT.BIN",
    };
    const char *want[] = {
      "CALC.BIN", "FILES.BIN", "CLOCK.BIN", "SYSMON.BIN", "CONSOLE.BIN",
      "HEX.BIN", "TASKS.BIN", "FIND.BIN", "DIFF.BIN", "NOTES.BIN",
      "UNIT.BIN", "MILLIPED.BIN", "PONG.BIN",
      "SHTEST.BIN", "EDITOR.BIN", "TEST.TXT", "NOTES.TXT",
    };
    set_menu(in, 17);
    menu_apps_first();
    check(menu_is(want, 17),
          "apps then games pinned; CONSOLE terminal first; tier order kept");
  }

  /* 1b) Games with no apps present: still surface to the front (stable). */
  {
    const char *in[] = { "SHTEST.BIN", "PONG.BIN", "EDITOR.BIN", "MILLIPED.BIN" };
    const char *want[] = { "PONG.BIN", "MILLIPED.BIN", "SHTEST.BIN", "EDITOR.BIN" };
    set_menu(in, 4);
    menu_apps_first();
    check(menu_is(want, 4), "games alone pin to the front when no apps present");
  }

  /* 2) No pinned apps present (desktop_test's two-file menu): unchanged. */
  {
    const char *in[] = { "NETTEST.BIN", "EDITOR.BIN" };
    set_menu(in, 2);
    menu_apps_first();
    check(menu_is(in, 2), "no pinned apps present -> order untouched");
  }

  /* 3) All entries pinned (apps_test harness case): unchanged. */
  {
    const char *in[] = {
      "FILES.BIN", "CALC.BIN", "CLOCK.BIN", "SYSMON.BIN", "HEX.BIN",
      "TASKS.BIN", "FIND.BIN", "DIFF.BIN", "NOTES.BIN", "UNIT.BIN",
      "PONG.BIN", "MILLIPED.BIN",
    };
    set_menu(in, 12);
    menu_apps_first();
    check(menu_is(in, 12), "all pinned (apps + games) -> order untouched");
  }

  /* 4) Display labels strip a trailing ".BIN" only. */
  {
    char out[16];
    menu_display_name("FILES.BIN", out, sizeof(out));
    check(strcmp(out, "FILES") == 0, "\"FILES.BIN\" displays as \"FILES\"");
    menu_display_name("SYSMON.BIN", out, sizeof(out));
    check(strcmp(out, "SYSMON") == 0, "\"SYSMON.BIN\" displays as \"SYSMON\"");
    menu_display_name("TEST.TXT", out, sizeof(out));
    check(strcmp(out, "TEST.TXT") == 0, "non-\".BIN\" name unchanged");
    menu_display_name("SH.BIN", out, sizeof(out));
    check(strcmp(out, "SH") == 0, "\"SH.BIN\" displays as \"SH\"");
    menu_display_name("PONG.BIN", out, sizeof(out));
    check(strcmp(out, "PONG") == 0, "\"PONG.BIN\" displays as \"PONG\"");
    menu_display_name("MILLIPED.BIN", out, sizeof(out));
    check(strcmp(out, "MILLIPED") == 0, "\"MILLIPED.BIN\" displays as \"MILLIPED\"");
    menu_display_name("console.bin", out, sizeof(out));
    check(strcmp(out, "console") == 0, "\"console.bin\" (lowercase 8.3) displays as \"console\"");
  }

  /* 5) load_menu() end-to-end through the mock read_dir override. */
  {
    mock_read_dir_reset();
    mock_read_dir_count = 6;
    snprintf(mock_read_dir_names[0], 32, "STRESS.BIN");
    snprintf(mock_read_dir_names[1], 32, "UNIT.BIN");
    snprintf(mock_read_dir_names[2], 32, "SHTEST.BIN");
    snprintf(mock_read_dir_names[3], 32, "FILES.BIN");
    snprintf(mock_read_dir_names[4], 32, "NOTES.TXT");
    snprintf(mock_read_dir_names[5], 32, "TASKS.BIN");
    load_menu();
    const char *want[] = {
      "UNIT.BIN", "FILES.BIN", "TASKS.BIN",
      "STRESS.BIN", "SHTEST.BIN", "NOTES.TXT",
    };
    check(menu_is(want, 6), "load_menu(): mock dir reordered, apps first");
  }

  /* 6) load_menu() on the default canned dir (editor_test's world): the
   *    editor stays at index 0 so the right-click-first-item flow holds. */
  {
    mock_read_dir_reset();
    load_menu();
    check(num_menu_items == 7 && strcmp(menu_items[0], "EDITOR.BIN") == 0,
          "default mock dir: EDITOR.BIN stays at menu index 0");
  }

  /* 7) GB-039 (2nd half): launch path builder for both tracks.  A scanned
   *    /GAMES title launches at its literal "/GAMES/<name>" path (works for
   *    native .BIN and ELF alike); a root entry launches as-is. */
  {
    char out[24];
    launcher_path_for(out, sizeof(out), "DOOM.BIN", 1);   /* scanned native */
    check(strcmp(out, "/GAMES/DOOM.BIN") == 0,
          "scanned .BIN launches as /GAMES/DOOM.BIN");
    launcher_path_for(out, sizeof(out), "pie", 1);        /* scanned ELF */
    check(strcmp(out, "/GAMES/pie") == 0,
          "scanned ELF launches as /GAMES/pie");
    launcher_path_for(out, sizeof(out), "PONG.BIN", 0);   /* root entry */
    check(strcmp(out, "PONG.BIN") == 0,
          "root entry launches unchanged (PONG.BIN)");
    launcher_path_for(out, sizeof(out), "FILES.BIN", 0);
    check(strcmp(out, "FILES.BIN") == 0,
          "root app launches unchanged (FILES.BIN)");
    launcher_path_for(out, sizeof(out), "STAR.BIN", 1);   /* lowercase .bin */
    check(strcmp(out, "/GAMES/STAR.BIN") == 0,
          "scanned lowercase .bin keeps its /GAMES path");
  }

  /* 8) GB-039: the /GAMES origin flag survives menu_apps_first's reorder, so
   *    a scanned entry still launches as /GAMES/<name> after tiering.
   *    CLOCK.BIN (pinned app) and PONG.BIN (pinned game) move to tier 1/2;
   *    the two /GAMES-scanned titles sit in tier 3 with their flag intact. */
  {
    const char *in[] = { "SHTEST.BIN", "HOBBIT.ELF", "CLOCK.BIN",
                         "PONG.BIN",   "PIE.BIN" };
    /*                   root        /GAMES      root app   root game  /GAMES */
    const int   fg[]  = { 0,          1,          0,
                          0,           1 };
    int n = 5;
    num_menu_items = n;
    for (int i = 0; i < n; i++) {
      int k = 0;
      while (in[i][k] && k < 15) { menu_items[i][k] = in[i][k]; k++; }
      menu_items[i][k] = '\0';
      menu_in_games[i] = fg[i];
    }
    menu_apps_first();
    /* CLOCK.BIN (app) then PONG.BIN (game) then the rest in order. */
    const char *want[] = { "CLOCK.BIN", "PONG.BIN", "SHTEST.BIN",
                           "HOBBIT.ELF", "PIE.BIN" };
    const int   wf[]   = { 0,          0,         0,
                           1,           1 };
    check(menu_is(want, n) && menu_in_games[0] == wf[0] &&
          menu_in_games[1] == wf[1] && menu_in_games[2] == wf[2] &&
          menu_in_games[3] == wf[3] && menu_in_games[4] == wf[4],
          "menu_apps_first(): /GAMES origin flag follows its entry");
    /* and the launch path for the scanned ones is still /GAMES/... */
    char out[24];
    launcher_path_for(out, sizeof(out), menu_items[3], menu_in_games[3]);
    check(strcmp(out, "/GAMES/HOBBIT.ELF") == 0,
          "scanned ELF still /GAMES/HOBBIT.ELF after reorder");
    launcher_path_for(out, sizeof(out), menu_items[4], menu_in_games[4]);
    check(strcmp(out, "/GAMES/PIE.BIN") == 0,
          "scanned .BIN still /GAMES/PIE.BIN after reorder");

    /* 8b) /APPS origin: a package-managed entry keeps its own launch path
     * through the same reorder (dpkg installs native programs there, and the
     * launcher must not send them to /GAMES). */
    const char *in2[] = { "SHTEST.BIN", "XEYES.BIN", "CALC.BIN", "PKGONE.BIN" };
    const int   fg2[] = { 0,          0,          0,          0 };
    const int   fa2[] = { 0,          0,          0,          1 };
    n = 4;
    num_menu_items = n;
    for (int i = 0; i < n; i++) {
      int k = 0;
      while (in2[i][k] && k < 15) { menu_items[i][k] = in2[i][k]; k++; }
      menu_items[i][k] = '\0';
      menu_in_games[i] = fg2[i];
      menu_in_apps[i] = fa2[i];
    }
    menu_apps_first();
    check(menu_in_apps[3] == 1 && menu_in_apps[0] == 0,
          "menu_apps_first(): /APPS origin flag follows its entry");
    launcher_path_for_dir(out, sizeof(out), "/APPS", menu_items[3]);
    check(strcmp(out, "/APPS/PKGONE.BIN") == 0,
          "package-managed entry launches as /APPS/PKGONE.BIN");
  }

  /* 9) GB-119: a staged fixture whose root index is beyond the OLD 128 [MENU]
   * cap must now be listed (old MAX_MENU_ITEMS truncated the dump at 128, so a
   * NEW name staged onto a >128-entry root was invisible to the evidence rig).
   * Inject 176 non-pinned root names; a name at index >=128 must be in menu_items
   * with the raised (256) cap, and would be absent at 128.  Falsifiable: bailing
   * the cap back to 128 drops INDEX175.BIN. */
  {
    mock_read_dir_reset();
    mock_read_dir_count = 176;
    char late[32];
    for (int i = 0; i < 176; i++)
      snprintf(mock_read_dir_names[i], sizeof mock_read_dir_names[i], "F%03d.BIN", i);
    num_menu_items = 0;
    load_menu();
    int found_late = 0;
    for (int i = 0; i < num_menu_items; i++)
      if (strcmp(menu_items[i], "F175.BIN") == 0) found_late = 1;
    check(num_menu_items >= 176 && found_late,
          "a root name at index 175 is listed (256 cap covers the 176-entry root; old 128 dropped it)");
    check(num_menu_items <= 256,
          "menu dump stays bounded (no unbounded growth / no truncation lie)");
    mock_read_dir_reset();
  }

  printf("[TEST] desktop menu: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
