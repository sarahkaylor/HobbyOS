/*
 * Portable host unit test for src/user/x11sess/xsess_services.h.
 * Compile & run on macOS or Linux:
 *   cc -Wall -Wextra -Werror -Isrc/user/x11sess tools/chrome/test_xsess_services.c -o /tmp/test_xsess_services && /tmp/test_xsess_services
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "xsess_services.h"

static char *g_pairs[32];
static int g_npairs;

static void record_kv(char *kv) {
  int klen = 0;
  while (kv[klen] && kv[klen] != '=') klen++;
  for (int i = 0; i < g_npairs; i++) {
    if (strncmp(g_pairs[i], kv, (size_t)klen + 1) == 0) {
      g_pairs[i] = kv;
      return;
    }
  }
  assert(g_npairs < 32);
  g_pairs[g_npairs++] = kv;
}

static const char *find_val(const char *key) {
  size_t n = strlen(key);
  for (int i = 0; i < g_npairs; i++) {
    if (strncmp(g_pairs[i], key, n) == 0 && g_pairs[i][n] == '=')
      return g_pairs[i] + n + 1;
  }
  return NULL;
}

static void test_env_parse(void) {
  char buf[] =
      "# comment line\n"
      "   # indented comment\r\n"
      "\n"
      "MALFORMED_NO_EQ\n"
      "=EMPTY_KEY\n"
      "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus\n"
      "  PULSE_SERVER=unix:/run/user/1000/pulse/native\r\n"
      "FONTCONFIG_FILE=/etc/fonts/fonts.conf\n"
      "FONTCONFIG_FILE=/custom/fonts.conf\n";

  g_npairs = 0;
  int added = xs_parse_env_buf(buf, record_kv);
  assert(added == 4);
  assert(g_npairs == 3);
  assert(strcmp(find_val("DBUS_SESSION_BUS_ADDRESS"),
                "unix:path=/run/user/1000/bus") == 0);
  assert(strcmp(find_val("PULSE_SERVER"),
                "unix:/run/user/1000/pulse/native") == 0);
  assert(strcmp(find_val("FONTCONFIG_FILE"), "/custom/fonts.conf") == 0);
}

static void test_start_argv_wrapping(void) {
  const char *path = NULL;
  char *argv[16];

  /* 1. Native HobbyOS binary (/DOOM.ELF) is NOT wrapped even when helper exists */
  {
    char line[] = "/DOOM.ELF -iwad /DOOM1.WAD";
    int argc = xs_prepare_start_argv(line, 1, 0, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 3);
    assert(strcmp(path, "/DOOM.ELF") == 0);
    assert(strcmp(argv[0], "/DOOM.ELF") == 0);
    assert(strcmp(argv[1], "-iwad") == 0);
    assert(strcmp(argv[2], "/DOOM1.WAD") == 0);
    assert(argv[3] == NULL);
  }

  /* 2. Linux Chrome binary (/usr/bin/google-chrome-stable) IS wrapped as hobby */
  {
    char line[] = "/usr/bin/google-chrome-stable --remote-debugging-port=9222 https://example.com";
    int argc = xs_prepare_start_argv(line, 1, 0, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 5);
    assert(strcmp(path, "/usr/bin/bash") == 0);
    assert(strcmp(argv[0], "/usr/bin/bash") == 0);
    assert(strcmp(argv[1], XSESS_RUN_AS_HOBBY) == 0);
    assert(strcmp(argv[2], "/usr/bin/google-chrome-stable") == 0);
    assert(strcmp(argv[3], "--remote-debugging-port=9222") == 0);
    assert(strcmp(argv[4], "https://example.com") == 0);
    assert(argv[5] == NULL);
  }

  /* 3. Explicit @root suppresses wrapping for /usr/ paths */
  {
    char line[] = "@root /usr/local/sbin/hobbyos-chrome-autoupdate";
    int argc = xs_prepare_start_argv(line, 1, 0, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 1);
    assert(strcmp(path, "/usr/local/sbin/hobbyos-chrome-autoupdate") == 0);
    assert(strcmp(argv[0], "/usr/local/sbin/hobbyos-chrome-autoupdate") == 0);
    assert(argv[1] == NULL);
  }

  /* 4. Explicit @hobby forces wrapping even when drop_disabled == 1 */
  {
    char line[] = "@hobby /opt/google/chrome/google-chrome";
    int argc = xs_prepare_start_argv(line, 1, 1, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 3);
    assert(strcmp(path, "/usr/bin/bash") == 0);
    assert(strcmp(argv[1], XSESS_RUN_AS_HOBBY) == 0);
    assert(strcmp(argv[2], "/opt/google/chrome/google-chrome") == 0);
  }

  /* 5. Native-only disk (have_hobby_helper == 0) never wraps */
  {
    char line[] = "/usr/bin/google-chrome-stable";
    int argc = xs_prepare_start_argv(line, 0, 0, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 1);
    assert(strcmp(path, "/usr/bin/google-chrome-stable") == 0);
  }

  /* 6. drop_disabled == 1 skips auto-wrapping for /usr/ paths */
  {
    char line[] = "/usr/bin/google-chrome-stable";
    int argc = xs_prepare_start_argv(line, 1, 1, "/usr/bin/bash", &path, argv, 16);
    assert(argc == 1);
    assert(strcmp(path, "/usr/bin/google-chrome-stable") == 0);
  }

  /* 7. Empty / prefix-only lines return 0 cleanly */
  {
    char line1[] = "   \t  ";
    char line2[] = "@hobby";
    assert(xs_prepare_start_argv(line1, 1, 0, "/usr/bin/bash", &path, argv, 16) == 0);
    assert(xs_prepare_start_argv(line2, 1, 0, "/usr/bin/bash", &path, argv, 16) == 0);
  }
}

int main(void) {
  test_env_parse();
  test_start_argv_wrapping();
  puts("test_xsess_services: PASS");
  return 0;
}
