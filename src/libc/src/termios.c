/*
 * termios.c — the HobbyOS no-tty termios model (see termios.h).
 *
 * The desktop owns terminal modes: in terminal mode it delivers pre-raw
 * key bytes and performs no echo/line editing, so tcsetattr() only has
 * to record the caller's request and succeed.  Programs that save the
 * "shell mode" and restore it later (ncurses' reset_shell_mode) get
 * their own snapshot back, which is what they expect.
 */
#include <errno.h>
#include <string.h>
#include <termios.h>

#ifdef HOST_TEST
#define HB_NAME(name) hb_##name
#else
#define HB_NAME(name) name
#endif

/* Last set attr per fd is overkill; every fd shares one saved termios
 * (HobbyOS programs have one terminal at most).  This is the "shell
 * mode" snapshot ncurses restores on endwin(). */
static struct termios hb_tio = {
    /* c_iflag */ ICRNL | IXON,
    /* c_oflag */ OPOST | ONLCR,
    /* c_cflag */ CS8 | CREAD | B9600,
    /* c_lflag */ ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | IEXTEN,
    /* c_line  */ 0,
    /* c_cc    */ {0},
    /* speeds  */ B9600, B9600,
};

int HB_NAME(tcgetattr)(int fd, struct termios *t) {
  (void)fd;
  if (!t) {
    errno = EFAULT;
    return -1;
  }
  *t = hb_tio;
  return 0;
}

int HB_NAME(tcsetattr)(int fd, int optional_actions, const struct termios *t) {
  (void)fd;
  if (!t || (optional_actions != TCSANOW && optional_actions != TCSADRAIN &&
             optional_actions != TCSAFLUSH)) {
    errno = EINVAL;
    return -1;
  }
  hb_tio = *t;
  return 0;
}

int HB_NAME(tcflush)(int fd, int queue_selector) {
  (void)fd;
  if (queue_selector < TCIFLUSH || queue_selector > TCIOFLUSH) {
    errno = EINVAL;
    return -1;
  }
  return 0; /* no kernel queues to flush */
}

int HB_NAME(tcdrain)(int fd) {
  (void)fd;
  return 0; /* every write is already synchronous on the desktop pipe */
}

int HB_NAME(tcflow)(int fd, int action) {
  (void)fd;
  if (action < TCOOFF || action > TCION) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

int HB_NAME(tcsendbreak)(int fd, int duration) {
  (void)fd;
  (void)duration;
  return 0;
}

void HB_NAME(cfmakeraw)(struct termios *t) {
  if (!t) return;
  t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR |
                  ICRNL | IXON);
  t->c_oflag &= ~OPOST;
  t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  t->c_cflag &= ~(CSIZE | PARENB);
  t->c_cflag |= CS8;
  t->c_cc[VMIN] = 1;
  t->c_cc[VTIME] = 0;
}

speed_t HB_NAME(cfgetispeed)(const struct termios *t) {
  return t ? t->c_ispeed : 0;
}

speed_t HB_NAME(cfgetospeed)(const struct termios *t) {
  return t ? t->c_ospeed : 0;
}

int HB_NAME(cfsetispeed)(struct termios *t, speed_t speed) {
  if (!t) {
    errno = EINVAL;
    return -1;
  }
  t->c_ispeed = speed;
  return 0;
}

int HB_NAME(cfsetospeed)(struct termios *t, speed_t speed) {
  if (!t) {
    errno = EINVAL;
    return -1;
  }
  t->c_ospeed = speed;
  return 0;
}

int HB_NAME(cfsetspeed)(struct termios *t, speed_t speed) {
  if (!t) {
    errno = EINVAL;
    return -1;
  }
  t->c_ispeed = speed;
  t->c_ospeed = speed;
  return 0;
}
