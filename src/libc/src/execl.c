/*
 * execl.c — execl/execlp/execle convenience wrappers over execv/execvp.
 * The argv vector is built on the stack; exec only returns on failure.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>

static int hb_exec_va(const char *path, const char *arg0, va_list ap,
                      char *const envp[], int use_path) {
  va_list count;
  int n = 1;
  char **argv;
  const char *a;

  va_copy(count, ap);
  while (va_arg(count, const char *) != NULL) n++;
  va_end(count);
  argv = malloc((size_t)(n + 1) * sizeof(char *));
  if (!argv) return -1;
  argv[0] = (char *)arg0;
  for (int i = 1; i < n; i++) argv[i] = va_arg(ap, char *);
  argv[n] = NULL;
  if (envp)
    execve(path, argv, envp);
  else if (use_path)
    execvp(path, argv);
  else
    execv(path, argv);
  free(argv);
  return -1;
}

int execl(const char *path, const char *arg0, ...) {
  va_list ap;
  int r;
  va_start(ap, arg0);
  r = hb_exec_va(path, arg0, ap, NULL, 0);
  va_end(ap);
  return r;
}

int execlp(const char *file, const char *arg0, ...) {
  va_list ap;
  int r;
  va_start(ap, arg0);
  r = hb_exec_va(file, arg0, ap, NULL, 1);
  va_end(ap);
  return r;
}

int execle(const char *path, const char *arg0, ...) {
  va_list ap;
  char *const *envp;
  int r;
  va_start(ap, arg0);
  /* execle's last fixed argument is the environment pointer. */
  {
    va_list scan;
    va_copy(scan, ap);
    while (va_arg(scan, const char *) != NULL) { }
    envp = va_arg(scan, char *const *);
    va_end(scan);
  }
  r = hb_exec_va(path, arg0, ap, envp, 0);
  va_end(ap);
  return r;
}
