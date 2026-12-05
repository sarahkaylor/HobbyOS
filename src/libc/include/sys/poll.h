/* sys/poll.h — the historical alias for <poll.h> (Linux provides both).
 *
 * GLib's meson asks specifically for <sys/poll.h> and then derives the
 * g_poll* values in glibconfig.h from it; the sysroot's implementation is
 * <poll.h>, so this is a pure forwarder. */
#ifndef HOBBYOS_SYS_POLL_H
#define HOBBYOS_SYS_POLL_H
#include <poll.h>
#endif
