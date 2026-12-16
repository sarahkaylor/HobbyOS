/* sh_aux.c -- shell-only libc extras, linked ONLY into sh.bin (never
 * archived into libc.a).
 *
 * SH.BIN now links libc_stdlib.o for the environment table (setenv /
 * unsetenv), so the shell's atoi/atol/strtoul come from stdlib.o and the
 * old sh-local copies were removed to avoid duplicate symbols.
 */
