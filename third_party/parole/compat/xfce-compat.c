/*
 * Minimal Xfce 4 compatibility layer for Parole on HobbyOS.
 *
 * Parole is tied to libxfce4util, libxfce4ui and xfconf.  HobbyOS ships GTK3
 * but not the Xfce desktop stack or a D-Bus session bus.  This file supplies
 * the small subset Parole actually calls: the XfceRc parser, resource-path
 * lookup, signal helpers, session-manager stubs, and an in-memory xfconf
 * channel.  Settings therefore work for the running session without a
 * daemon; they are not persisted across boots.
 */
#include <gtk/gtk.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>

#include "libxfce4util/libxfce4util.h"
#include "libxfce4ui/libxfce4ui.h"
#include "xfconf/xfconf.h"

/* ------------------------------------------------------------------ */
/* XfceRc                                                             */
/* ------------------------------------------------------------------ */
struct _XfceRc {
  GKeyFile *keyfile;
  gchar *group;
};

XfceRc *
xfce_rc_simple_open (const gchar *filename, gboolean readonly)
{
  XfceRc *rc = g_new0 (XfceRc, 1);
  (void) readonly;
  rc->keyfile = g_key_file_new ();
  if (filename)
    g_key_file_load_from_file (rc->keyfile, filename, G_KEY_FILE_NONE, NULL);
  return rc;
}

void
xfce_rc_close (XfceRc *rc)
{
  if (!rc) return;
  g_key_file_free (rc->keyfile);
  g_free (rc->group);
  g_free (rc);
}

gboolean
xfce_rc_has_group (XfceRc *rc, const gchar *group)
{
  return rc && g_key_file_has_group (rc->keyfile, group);
}

void
xfce_rc_set_group (XfceRc *rc, const gchar *group)
{
  if (!rc) return;
  g_free (rc->group);
  rc->group = g_strdup (group);
}

const gchar *
xfce_rc_read_entry (XfceRc *rc, const gchar *key, const gchar *fallback)
{
  gchar *value;
  if (!rc) return fallback;
  value = g_key_file_get_string (rc->keyfile, rc->group, key, NULL);
  if (!value) return fallback;
  /* Parole uses the returned value transiently; keep it alive for the
   * lifetime of the rc handle (small, bounded settings file). */
  return value;
}

gint
xfce_rc_read_int_entry (XfceRc *rc, const gchar *key, gint fallback)
{
  GError *error = NULL;
  gint value;
  if (!rc) return fallback;
  value = g_key_file_get_integer (rc->keyfile, rc->group, key, &error);
  if (error) { g_error_free (error); return fallback; }
  return value;
}

/* ------------------------------------------------------------------ */
/* Xfce resource paths                                                */
/* ------------------------------------------------------------------ */
static const gchar *
resource_root (XfceResourceType type)
{
  switch (type) {
    case XFCE_RESOURCE_CONFIG: return g_get_user_config_dir ();
    case XFCE_RESOURCE_CACHE:  return g_get_user_cache_dir ();
    case XFCE_RESOURCE_DATA:
    default:                   return g_get_user_data_dir ();
  }
}

gchar *
xfce_resource_lookup (XfceResourceType type, const gchar *relpath)
{
  gchar *path = g_build_filename (resource_root (type), relpath, NULL);
  if (g_file_test (path, G_FILE_TEST_EXISTS))
    return path;
  g_free (path);
  return NULL;
}

gchar *
xfce_resource_save_location (XfceResourceType type, const gchar *relpath,
                             gboolean create)
{
  gchar *path = g_build_filename (resource_root (type), relpath, NULL);
  if (create) {
    gchar *dir = g_path_get_dirname (path);
    g_mkdir_with_parents (dir, 0755);
    g_free (dir);
  }
  return path;
}

void
xfce_textdomain (const gchar *package, const gchar *localedir,
                 const gchar *encoding)
{
  (void) package; (void) localedir; (void) encoding;
}

/* ------------------------------------------------------------------ */
/* POSIX signal helper                                                */
/* ------------------------------------------------------------------ */
static void (*signal_handlers[NSIG]) (gint, gpointer);
static gpointer signal_data[NSIG];

static void
signal_trampoline (gint sig)
{
  if (signal_handlers[sig])
    signal_handlers[sig] (sig, signal_data[sig]);
}

gboolean
xfce_posix_signal_handler_init (GError **error)
{
  (void) error;
  return TRUE;
}

void
xfce_posix_signal_handler_set_handler (gint sig,
                                       void (*handler) (gint, gpointer),
                                       gpointer user_data,
                                       GDestroyNotify destroy)
{
  (void) destroy;
  if (sig <= 0 || sig >= NSIG) return;
  signal_handlers[sig] = handler;
  signal_data[sig] = user_data;
  signal (sig, signal_trampoline);
}

/* ------------------------------------------------------------------ */
/* libxfce4ui stubs                                                   */
/* ------------------------------------------------------------------ */
struct _XfceSMClient { GObject parent_instance; };
struct _XfceSMClientClass { GObjectClass parent_class; };

G_DEFINE_TYPE (XfceSMClient, xfce_sm_client, G_TYPE_OBJECT)

static void xfce_sm_client_class_init (XfceSMClientClass *klass) { (void) klass; }
static void xfce_sm_client_init (XfceSMClient *self) { (void) self; }

XfceSMClient *
xfce_sm_client_get_full (gint restart_style, const gchar *priority,
                         const gchar *client_id, const gchar *current_dir,
                         const gchar * const *restart_command,
                         const gchar *desktop_file)
{
  (void) restart_style; (void) priority; (void) client_id;
  (void) current_dir; (void) restart_command; (void) desktop_file;
  return g_object_new (xfce_sm_client_get_type (), NULL);
}

gboolean
xfce_sm_client_connect (XfceSMClient *client, GError **error)
{
  (void) client; (void) error;
  return FALSE; /* no session manager on HobbyOS */
}

void
xfce_dialog_show_help_with_version (GtkWindow *parent, const gchar *app,
                                    const gchar *page, const gchar *section,
                                    const gchar *version)
{
  (void) parent; (void) app; (void) page; (void) section; (void) version;
}

/* ------------------------------------------------------------------ */
/* xfconf: in-memory channel                                          */
/* ------------------------------------------------------------------ */
struct _XfconfChannel {
  GObject parent_instance;
  gchar *name;
  GHashTable *props; /* gchar* -> gchar* */
};
struct _XfconfChannelClass { GObjectClass parent_class; };

G_DEFINE_TYPE (XfconfChannel, xfconf_channel, G_TYPE_OBJECT)

enum { PROPERTY_CHANGED, LAST_SIGNAL };
static guint signals[LAST_SIGNAL];

static void
xfconf_channel_finalize (GObject *obj)
{
  XfconfChannel *ch = (XfconfChannel *) obj;
  g_free (ch->name);
  g_hash_table_destroy (ch->props);
  G_OBJECT_CLASS (xfconf_channel_parent_class)->finalize (obj);
}

static void
xfconf_channel_class_init (XfconfChannelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->finalize = xfconf_channel_finalize;

  signals[PROPERTY_CHANGED] =
    g_signal_new ("property-changed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                  g_cclosure_marshal_generic,
                  G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_VALUE);
}

static void
xfconf_channel_init (XfconfChannel *ch)
{
  ch->props = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
}

gboolean xfconf_init (GError **error) { (void) error; return TRUE; }
gboolean xfconf_init_failed (void) { return FALSE; }

static GHashTable *channels;

XfconfChannel *
xfconf_channel_get (const gchar *name)
{
  XfconfChannel *ch;
  if (!channels)
    channels = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  ch = g_hash_table_lookup (channels, name);
  if (!ch) {
    ch = g_object_new (xfconf_channel_get_type (), NULL);
    ch->name = g_strdup (name);
    g_hash_table_insert (channels, g_strdup (name), ch);
  }
  return ch;
}

gboolean
xfconf_channel_has_property (XfconfChannel *ch, const gchar *prop)
{
  return ch && g_hash_table_contains (ch->props, prop);
}

gboolean
xfconf_channel_get_property (XfconfChannel *ch, const gchar *prop, GValue *value)
{
  const gchar *s;
  if (!ch || !g_hash_table_lookup_extended (ch->props, prop, NULL, (gpointer *)&s))
    return FALSE;
  g_value_init (value, G_TYPE_STRING);
  g_value_set_string (value, s);
  return TRUE;
}

static void
channel_store (XfconfChannel *ch, const gchar *prop, const gchar *value)
{
  gchar *old = g_hash_table_lookup (ch->props, prop);
  g_free (old);
  g_hash_table_insert (ch->props, g_strdup (prop), g_strdup (value ? value : ""));
  GValue v = G_VALUE_INIT;
  g_value_init (&v, G_TYPE_STRING);
  g_value_set_string (&v, value ? value : "");
  g_signal_emit (ch, signals[PROPERTY_CHANGED], 0, prop, &v);
  g_value_unset (&v);
}

gboolean
xfconf_channel_set_property (XfconfChannel *ch, const gchar *prop, const GValue *value)
{
  gchar *s = NULL;
  if (!ch) return FALSE;
  if (G_VALUE_HOLDS_STRING (value)) {
    s = g_value_dup_string (value);
  } else if (G_VALUE_HOLDS (value, G_TYPE_STRV)) {
    gchar **v = g_value_get_boxed (value);
    s = g_strjoinv (";", v);
  } else {
    GValue dst = G_VALUE_INIT;
    g_value_init (&dst, G_TYPE_STRING);
    if (g_value_transform (value, &dst)) s = g_value_dup_string (&dst);
    g_value_unset (&dst);
  }
  if (s) { channel_store (ch, prop, s); g_free (s); }
  return s != NULL;
}

void
xfconf_channel_set_string (XfconfChannel *ch, const gchar *prop, const gchar *value)
{
  channel_store (ch, prop, value);
}

void
xfconf_channel_set_string_list (XfconfChannel *ch, const gchar *prop,
                                const gchar * const *values)
{
  gchar *s = g_strjoinv (";", (gchar **) values);
  channel_store (ch, prop, s);
  g_free (s);
}

gchar **
xfconf_channel_get_string_list (XfconfChannel *ch, const gchar *prop)
{
  const gchar *s;
  if (!ch || !g_hash_table_lookup_extended (ch->props, prop, NULL, (gpointer *)&s))
    return NULL;
  if (!s || !*s) return NULL;
  return g_strsplit (s, ";", 0);
}

void
xfconf_channel_reset_property (XfconfChannel *ch, const gchar *prop,
                               gboolean recursive)
{
  (void) recursive;
  if (!ch) return;
  g_hash_table_remove (ch->props, prop);
  channel_store (ch, prop, "");
}
