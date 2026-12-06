#ifndef HOBBYOS_LIBXFCE4UI_H
#define HOBBYOS_LIBXFCE4UI_H

#include <gtk/gtk.h>
#include <libxfce4util/libxfce4util.h>

G_BEGIN_DECLS

#define XFCE_LICENSE_GPL "GPL-2.0-or-later"
#define XFCE_SM_CLIENT_RESTART_NORMAL 0
#define XFCE_SM_CLIENT_PRIORITY_DEFAULT "default"

typedef struct _XfceSMClient XfceSMClient;
typedef struct _XfceSMClientClass XfceSMClientClass;

GType xfce_sm_client_get_type (void);
XfceSMClient *xfce_sm_client_get_full (gint restart_style,
                                       const gchar *priority,
                                       const gchar *client_id,
                                       const gchar *current_dir,
                                       const gchar * const *restart_command,
                                       const gchar *desktop_file);
gboolean xfce_sm_client_connect (XfceSMClient *client, GError **error);

void xfce_dialog_show_help_with_version (GtkWindow *parent, const gchar *app,
                                         const gchar *page,
                                         const gchar *section,
                                         const gchar *version);

G_END_DECLS

#endif
