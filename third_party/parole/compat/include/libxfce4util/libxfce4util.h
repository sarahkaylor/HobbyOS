#ifndef HOBBYOS_LIBXFCE4UTIL_H
#define HOBBYOS_LIBXFCE4UTIL_H

#include <glib.h>
#include <libintl.h>

#ifndef _
#define _(String) (String)
#endif
#ifndef N_
#define N_(String) (String)
#endif
#define XFCE_LICENSE_GPL "GPL-2.0-or-later"

#ifndef TRACE
#define TRACE(...) do { } while (0)
#endif

G_BEGIN_DECLS

typedef struct _XfceRc XfceRc;

typedef enum {
  XFCE_RESOURCE_DATA,
  XFCE_RESOURCE_CONFIG,
  XFCE_RESOURCE_CACHE,
  XFCE_RESOURCE_ICONS,
  XFCE_RESOURCE_THEMES
} XfceResourceType;

XfceRc *xfce_rc_simple_open (const gchar *filename, gboolean readonly);
void xfce_rc_close (XfceRc *rc);
gboolean xfce_rc_has_group (XfceRc *rc, const gchar *group);
void xfce_rc_set_group (XfceRc *rc, const gchar *group);
const gchar *xfce_rc_read_entry (XfceRc *rc, const gchar *key,
                                 const gchar *fallback);
gint xfce_rc_read_int_entry (XfceRc *rc, const gchar *key, gint fallback);

gchar *xfce_resource_lookup (XfceResourceType type, const gchar *relpath);
gchar *xfce_resource_save_location (XfceResourceType type,
                                    const gchar *relpath, gboolean create);

void xfce_textdomain (const gchar *package, const gchar *localedir,
                      const gchar *encoding);

gboolean xfce_posix_signal_handler_init (GError **error);
void xfce_posix_signal_handler_set_handler (gint sig,
                                            void (*handler) (gint, gpointer),
                                            gpointer user_data,
                                            GDestroyNotify destroy);

G_END_DECLS

#endif
