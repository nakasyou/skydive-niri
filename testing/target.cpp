// A pair of empty GTK windows in the disposable test compositor.
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
static gboolean received(GtkWidget *w, GdkEvent *e, gpointer unused) {
  if (e->type == GDK_KEY_PRESS || e->type == GDK_BUTTON_PRESS) {
    puts(e->type == GDK_BUTTON_PRESS                      ? "click"
         : gdk_keyval_to_unicode(e->key.keyval) == 0x3042 ? "unicode"
                                                          : "key");
    fflush(stdout);
    return TRUE;
  }
  return FALSE;
}
int main(int argc, char **argv) {
  if (!getenv("SDN_TEST_DIR") || argc != 2)
    return 1;
  gtk_init(&argc, &argv);
  GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(window), argv[1]);
  gtk_window_set_default_size(GTK_WINDOW(window), 300, 200);
  gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK | GDK_KEY_PRESS_MASK);
  g_signal_connect(window, "event", G_CALLBACK(received), NULL);
  gtk_widget_show_all(window);
  gtk_main();
}
