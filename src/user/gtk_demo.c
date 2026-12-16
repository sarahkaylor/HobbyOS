/*
 * gtk_demo.c — GTK 3 acceptance program for HobbyOS.
 *
 * Runs inside the IceWM session (DISPLAY from xsession).  It opens a
 * decorated window, draws with cairo into a GtkDrawingArea, offers a Quit
 * button, and quits by itself after a few seconds so an automated QEMU run
 * always terminates.  Milestones go to stdout as "[GTK] ..." lines (the
 * serial console is the test's evidence channel) and /GTK.OK is written
 * after gtk_main() returns.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <gtk/gtk.h>

static GtkWidget *g_window;
static int g_drew;

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
  int w = gtk_widget_get_allocated_width(widget);
  int h = gtk_widget_get_allocated_height(widget);
  cairo_pattern_t *pat;

  (void)data;
  pat = cairo_pattern_create_linear(0, 0, w, h);
  cairo_pattern_add_color_stop_rgb(pat, 0.0, 0.10, 0.20, 0.55);
  cairo_pattern_add_color_stop_rgb(pat, 1.0, 0.60, 0.10, 0.30);
  cairo_set_source(cr, pat);
  cairo_paint(cr);
  cairo_pattern_destroy(pat);

  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 22);
  cairo_move_to(cr, 16, h / 2.0 - 6);
  cairo_show_text(cr, "GTK 3.24 on HobbyOS");

  cairo_set_source_rgb(cr, 1, 1, 0.4);
  cairo_rectangle(cr, 15.5, h / 2.0 + 10.5, w - 31, 3);
  cairo_fill(cr);

  if (!g_drew) {
    g_drew = 1;
    printf("[GTK] draw ok (%dx%d)\n", w, h);
    fflush(stdout);
  }
  return FALSE;
}

static gboolean on_timeout(gpointer data) {
  (void)data;
  printf("[GTK] timeout quit\n");
  fflush(stdout);
  if (g_window) gtk_widget_destroy(g_window);
  return FALSE;
}

static void on_clicked(GtkWidget *button, gpointer data) {
  (void)button;
  (void)data;
  printf("[GTK] button clicked\n");
  fflush(stdout);
  if (g_window) gtk_widget_destroy(g_window);
}

static void on_destroy(GtkWidget *w, gpointer data) {
  (void)w;
  (void)data;
  gtk_main_quit();
}

static void write_ok(void) {
  int fd = open("/GTK.OK", O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd >= 0) {
    const char *msg = "gtk_demo: init/draw/main/quit ok\n";
    write(fd, msg, strlen(msg));
    close(fd);
  }
}

int main(int argc, char **argv) {
  GtkWidget *box, *label, *area, *button;

  printf("[GTK] starting (argv0=%s)\n", argc > 0 ? argv[0] : "?");
  fflush(stdout);

  if (!gtk_init_check(&argc, &argv)) {
    printf("[GTK] FAILED: gtk_init_check (no display?)\n");
    fflush(stdout);
    return 1;
  }
  printf("[GTK] init ok\n");
  fflush(stdout);

  g_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(g_window), "HobbyOS GTK 3 Demo");
  gtk_window_set_default_size(GTK_WINDOW(g_window), 420, 260);
  g_signal_connect(g_window, "destroy", G_CALLBACK(on_destroy), NULL);

  box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_container_set_border_width(GTK_CONTAINER(box), 8);
  gtk_container_add(GTK_CONTAINER(g_window), box);

  label = gtk_label_new("Hello from GTK 3 on HobbyOS");
  gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);

  area = gtk_drawing_area_new();
  gtk_widget_set_size_request(area, 380, 120);
  g_signal_connect(area, "draw", G_CALLBACK(on_draw), NULL);
  gtk_box_pack_start(GTK_BOX(box), area, TRUE, TRUE, 0);

  button = gtk_button_new_with_label("Quit");
  g_signal_connect(button, "clicked", G_CALLBACK(on_clicked), NULL);
  gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);

  gtk_widget_show_all(g_window);
  printf("[GTK] window shown\n");
  fflush(stdout);

  g_timeout_add(6000, on_timeout, NULL);
  gtk_main();

  printf("[GTK] main returned\n");
  fflush(stdout);
  write_ok();
  return 0;
}
