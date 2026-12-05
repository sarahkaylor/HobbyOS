/*
 * termios.h — HobbyOS sysroot terminal-mode surface.
 *
 * HobbyOS has no tty driver and no SYS_IOCTL class: the desktop owns
 * terminal modes.  A full-screen program's "terminal" is the desktop
 * window it was spawned into (the ESC ] V terminal protocol, see
 * src/user/graphics/window.c), and key input arrives as pre-composed
 * bytes on fd 0.  This header therefore describes the standard Linux
 * termios shapes so ported code (ncurses, readline, ...) compiles, and
 * termios.c implements them as a per-process saved-termios model:
 *
 *   - tcgetattr() reports a sane cooked-mode line discipline;
 *   - tcsetattr() records the requested modes and succeeds (the desktop
 *     does no echo and no line editing in terminal mode, so the modes
 *     are advisory);
 *   - cfmakeraw() is the standard flag computation over this struct.
 *
 * The grid size is NOT obtained here: a program asks ioctl(0,
 * TIOCGWINSZ), which performs the desktop terminal-mode opt-in and reads
 * the ESC ] S reply (src/libc/src/ioctl.c).
 */
#ifndef HOBBYOS_TERMIOS_H
#define HOBBYOS_TERMIOS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

#define NCCS 32

struct termios {
  tcflag_t c_iflag;
  tcflag_t c_oflag;
  tcflag_t c_cflag;
  tcflag_t c_lflag;
  cc_t c_line;
  cc_t c_cc[NCCS];
  speed_t c_ispeed;
  speed_t c_ospeed;
};

/* ---- c_cc indices (Linux values; ported code indexes by name only) ---- */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSWTC    7
#define VSTART   8
#define VSTOP    9
#define VSUSP   10
#define VEOL    11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE 14
#define VLNEXT  15
#define VEOL2   16

/* ---- c_iflag ---- */
#define IGNBRK  0000001
#define BRKINT  0000002
#define IGNPAR  0000004
#define PARMRK  0000010
#define INPCK   0000020
#define ISTRIP  0000040
#define INLCR   0000100
#define IGNCR   0000200
#define ICRNL   0000400
#define IUCLC   0001000
#define IXON    0002000
#define IXANY   0004000
#define IXOFF   0010000
#define IMAXBEL 0020000
#define IUTF8   0040000

/* ---- c_oflag ---- */
#define OPOST  0000001
#define OLCUC  0000002
#define ONLCR  0000004
#define OCRNL  0000010
#define ONOCR  0000020
#define ONLRET 0000040
#define OFILL  0000100
#define OFDEL  0000200

/* ---- c_cflag ---- */
#define CSIZE  0000060
#define CS5    0000000
#define CS6    0000020
#define CS7    0000040
#define CS8    0000060
#define CSTOPB 0000100
#define CREAD  0000200
#define PARENB 0000400
#define PARODD 0001000
#define HUPCL  0002000
#define CLOCAL 0004000

/* ---- c_lflag ---- */
#define ISIG    0000001
#define ICANON  0000002
#define XCASE   0000004
#define ECHO    0000010
#define ECHOE   0000020
#define ECHOK   0000040
#define ECHONL  0000100
#define NOFLSH  0000200
#define TOSTOP  0000400
#define ECHOCTL 0001000
#define ECHOPRT 0002000
#define ECHOKE  0004000
#define FLUSHO  0010000
#define PENDIN  0040000
#define IEXTEN  0100000

/* ---- baud rates (only B0/B9600/B115200 carry meaning; the rest are
 *      accepted by cfset[io]speed and reported back) ---- */
#define B0      0000000
#define B50     0000001
#define B75     0000002
#define B110    0000003
#define B134    0000004
#define B150    0000005
#define B200    0000006
#define B300    0000007
#define B600    0000010
#define B1200   0000011
#define B1800   0000012
#define B2400   0000013
#define B4800   0000014
#define B9600   0000015
#define B19200  0000016
#define B38400  0000017
#define B57600  0010001
#define B115200 0010002

/* ---- tcsetattr action ---- */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

/* ---- tcflush queue selector ---- */
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

/* ---- tcflow action ---- */
#define TCOOFF 0
#define TCOON  1
#define TCIOFF 2
#define TCION  3

int tcgetattr(int fd, struct termios *termios_p);
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p);
int tcflush(int fd, int queue_selector);
int tcdrain(int fd);
int tcflow(int fd, int action);
int tcsendbreak(int fd, int duration);
void cfmakeraw(struct termios *termios_p);
speed_t cfgetispeed(const struct termios *termios_p);
speed_t cfgetospeed(const struct termios *termios_p);
int cfsetispeed(struct termios *termios_p, speed_t speed);
int cfsetospeed(struct termios *termios_p, speed_t speed);
int cfsetspeed(struct termios *termios_p, speed_t speed);

/* HobbyOS extension: the terminal-mode grid size discovered by the
 * ioctl(0, TIOCGWINSZ) handshake, 0/0 when no desktop answered. */
int hbterm_size(int *rows, int *cols);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_TERMIOS_H */
