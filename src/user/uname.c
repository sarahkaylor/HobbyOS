/* src/user/uname.c — HobbyOS `uname` command.
 *
 * GNU-compatible option surface, reporting the native HobbyOS identity from
 * libc uname(): sysname / operating-system is "HobbyOS" (never Linux), with
 * the HobbyOS release/version and per-arch machine.  The /UNAME.BIN native
 * command is preferred by the HobbyOS shell; Linux-ABI shells use the staged
 * /usr/local/bin/uname wrapper so every uname surface agrees.
 */
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>

#define F_S (1u << 0) /* kernel name */
#define F_N (1u << 1) /* nodename */
#define F_R (1u << 2) /* kernel release */
#define F_V (1u << 3) /* kernel version */
#define F_M (1u << 4) /* machine */
#define F_P (1u << 5) /* processor */
#define F_I (1u << 6) /* hardware platform */
#define F_O (1u << 7) /* operating system */
#define F_ALL (1u << 8)

static void usage(FILE *out) {
  fprintf(out,
          "Usage: uname [OPTION]...\n"
          "Print certain system information.  With no OPTION, same as -s.\n"
          "\n"
          "  -a, --all                print all information, in the following order,\n"
          "                             except omit -p and -i if unknown\n"
          "  -s, --kernel-name        print the kernel name\n"
          "  -n, --nodename           print the network node hostname\n"
          "  -r, --kernel-release     print the kernel release\n"
          "  -v, --kernel-version     print the kernel version\n"
          "  -m, --machine            print the machine hardware name\n"
          "  -p, --processor          print the processor type (non-portable)\n"
          "  -i, --hardware-platform  print the hardware platform (non-portable)\n"
          "  -o, --operating-system   print the operating system\n"
          "      --help               display this help and exit\n"
          "      --version            output version information and exit\n");
}

static void emit(const char *s, int *first) {
  if (!*first) fputc(' ', stdout);
  fputs(s, stdout);
  *first = 0;
}

int main(int argc, char **argv) {
  unsigned sel = 0;
  unsigned explicit_fields = 0;
  int saw_all = 0;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--") == 0) {
      if (i + 1 < argc) {
        fprintf(stderr, "uname: extra operand '%s'\n", argv[i + 1]);
        return 1;
      }
      break;
    }
    if (a[0] == '-' && a[1] == '-') {
      if (strcmp(a, "--all") == 0) {
        saw_all = 1;
        sel |= F_ALL;
      } else if (strcmp(a, "--kernel-name") == 0) {
        sel |= F_S;
        explicit_fields |= F_S;
      } else if (strcmp(a, "--nodename") == 0) {
        sel |= F_N;
        explicit_fields |= F_N;
      } else if (strcmp(a, "--kernel-release") == 0) {
        sel |= F_R;
        explicit_fields |= F_R;
      } else if (strcmp(a, "--kernel-version") == 0) {
        sel |= F_V;
        explicit_fields |= F_V;
      } else if (strcmp(a, "--machine") == 0) {
        sel |= F_M;
        explicit_fields |= F_M;
      } else if (strcmp(a, "--processor") == 0) {
        sel |= F_P;
        explicit_fields |= F_P;
      } else if (strcmp(a, "--hardware-platform") == 0) {
        sel |= F_I;
        explicit_fields |= F_I;
      } else if (strcmp(a, "--operating-system") == 0) {
        sel |= F_O;
        explicit_fields |= F_O;
      } else if (strcmp(a, "--help") == 0) {
        usage(stdout);
        return 0;
      } else if (strcmp(a, "--version") == 0) {
        puts("uname (HobbyOS) 1.0");
        return 0;
      } else {
        fprintf(stderr, "uname: unrecognized option '%s'\n", a);
        usage(stderr);
        return 1;
      }
      continue;
    }
    if (a[0] == '-' && a[1] != '\0') {
      for (const char *p = a + 1; *p; p++) {
        switch (*p) {
          case 'a': saw_all = 1; sel |= F_ALL; break;
          case 's': sel |= F_S; explicit_fields |= F_S; break;
          case 'n': sel |= F_N; explicit_fields |= F_N; break;
          case 'r': sel |= F_R; explicit_fields |= F_R; break;
          case 'v': sel |= F_V; explicit_fields |= F_V; break;
          case 'm': sel |= F_M; explicit_fields |= F_M; break;
          case 'p': sel |= F_P; explicit_fields |= F_P; break;
          case 'i': sel |= F_I; explicit_fields |= F_I; break;
          case 'o': sel |= F_O; explicit_fields |= F_O; break;
          default:
            fprintf(stderr, "uname: invalid option -- '%c'\n", *p);
            usage(stderr);
            return 1;
        }
      }
      continue;
    }
    fprintf(stderr, "uname: extra operand '%s'\n", a);
    return 1;
  }

  if (saw_all) {
    sel |= F_S | F_N | F_R | F_V | F_M | F_O;
    /* GNU uname omits -p/-i from --all unless they are known; HobbyOS does
       not claim a processor/hardware-platform string, so leave them out
       unless the caller explicitly asked for them. */
    if (explicit_fields & F_P) sel |= F_P;
    if (explicit_fields & F_I) sel |= F_I;
  } else if (!sel) {
    sel = F_S;
  }

  struct utsname u;
  if (uname(&u) != 0) {
    fprintf(stderr, "uname: cannot get system name\n");
    return 1;
  }

  int first = 1;
  /* Fixed output order, matching GNU uname. */
  if (sel & F_S) emit(u.sysname, &first);
  if (sel & F_N) emit(u.nodename, &first);
  if (sel & F_R) emit(u.release, &first);
  if (sel & F_V) emit(u.version, &first);
  if (sel & F_M) emit(u.machine, &first);
  if (sel & F_P) emit("unknown", &first);
  if (sel & F_I) emit("unknown", &first);
  if (sel & F_O) emit(u.sysname, &first);
  fputc('\n', stdout);
  return 0;
}
