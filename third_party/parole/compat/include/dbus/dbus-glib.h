#ifndef HOBBYOS_DBUS_GLIB_H
#define HOBBYOS_DBUS_GLIB_H

/*
 * HobbyOS has no D-Bus session bus.  Parole's D-Bus server/proxy code is kept
 * linkable by these no-op definitions; the player itself is a normal GTK app
 * and uses the in-process media list directly.
 */
#include <glib-object.h>

G_BEGIN_DECLS

typedef struct _DBusGConnection DBusGConnection;
typedef GObject DBusGProxy;

typedef struct {
  GCallback function;
  GClosureMarshal marshaller;
  gint offset;
} DBusGMethodInfo;

typedef struct {
  gint version;
  const DBusGMethodInfo *methods;
  gint n_methods;
  const char *signals;
  const char *args;
  const char *annotations;
} DBusGObjectInfo;

#define dbus_g_proxy_call(proxy, method, error, ...) (FALSE)
#define dbus_g_proxy_call_no_reply(proxy, method, ...) ((void)0)
#define dbus_g_connection_unref(conn) ((void)0)
#define dbus_g_connection_register_g_object(conn, path, obj) ((void)0)
#define dbus_g_object_type_install_info(type, info) ((void)0)
#define dbus_threads_init_default() (TRUE)

G_END_DECLS

#endif
