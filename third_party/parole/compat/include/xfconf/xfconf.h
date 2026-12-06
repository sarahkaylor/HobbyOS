#ifndef HOBBYOS_XFCONF_H
#define HOBBYOS_XFCONF_H

#include <glib-object.h>

G_BEGIN_DECLS

typedef struct _XfconfChannel XfconfChannel;
typedef struct _XfconfChannelClass XfconfChannelClass;

GType xfconf_channel_get_type (void);

gboolean xfconf_init (GError **error);
gboolean xfconf_init_failed (void);

XfconfChannel *xfconf_channel_get (const gchar *channel_name);

gboolean xfconf_channel_has_property (XfconfChannel *channel,
                                      const gchar *property);
gboolean xfconf_channel_get_property (XfconfChannel *channel,
                                      const gchar *property, GValue *value);
gboolean xfconf_channel_set_property (XfconfChannel *channel,
                                      const gchar *property,
                                      const GValue *value);
void xfconf_channel_set_string (XfconfChannel *channel, const gchar *property,
                                const gchar *value);
void xfconf_channel_set_string_list (XfconfChannel *channel,
                                     const gchar *property,
                                     const gchar * const *values);
gchar **xfconf_channel_get_string_list (XfconfChannel *channel,
                                        const gchar *property);
void xfconf_channel_reset_property (XfconfChannel *channel,
                                    const gchar *property, gboolean recursive);

G_END_DECLS

#endif
