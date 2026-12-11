#ifndef WLX_GTK_SHIM_H
#define WLX_GTK_SHIM_H

#include <cstdint>
#include <dlfcn.h>

// Minimal ABI-exact declarations for GLib, GObject, Cairo, Pango, GDK, and GTK2/GTK3
// Loaded dynamically via dlsym so no -dev headers are required to compile, and a single
// .wlx binary works in both GTK2 (doublecmd-gtk) and GTK3 (doublecmd-gtk3).

using gboolean  = int;
using gint      = int;
using guint     = unsigned int;
using gint8     = signed char;
using gint16    = short;
using guint16   = unsigned short;
using guint32   = uint32_t;
using gulong    = unsigned long;
using gsize     = size_t;
using gdouble   = double;
using gchar     = char;
using guchar    = unsigned char;
using gpointer  = void*;
using GType     = gsize;

struct GObject;
struct GTypeClass { GType g_type; };
struct GTypeInstance { GTypeClass* g_class; };

struct GtkWidget;
struct GtkContainer;
struct GtkClipboard;
struct GdkWindow;
struct GdkPixbuf;
using GdkAtom = gpointer;

struct cairo_t;
struct cairo_surface_t;
struct PangoLayout;
struct PangoFontDescription;

struct GtkAllocation {
    gint x;
    gint y;
    gint width;
    gint height;
};

// GTK2 frozen event structs (used when is_gtk3 == false; GTK3 uses accessor functions)
struct GdkEventButtonGtk2 {
    int        type;
    GdkWindow* window;
    gint8      send_event;
    guint32    time;
    gdouble    x;
    gdouble    y;
    gdouble*   axes;
    guint      state;
    guint      button;
    gpointer   device;
    gdouble    x_root;
    gdouble    y_root;
};

struct GdkEventScrollGtk2 {
    int        type;
    GdkWindow* window;
    gint8      send_event;
    guint32    time;
    gdouble    x;
    gdouble    y;
    guint      state;
    int        direction;
    gpointer   device;
    gdouble    x_root;
    gdouble    y_root;
};

struct GdkEventKeyGtk2 {
    int        type;
    GdkWindow* window;
    gint8      send_event;
    guint32    time;
    guint      state;
    guint      keyval;
    gint       length;
    gchar*     string;
    guint16    hardware_keycode;
    guchar     group;
    guint      is_modifier : 1;
};

using GCallback      = void (*)(void);
using GClosureNotify = void (*)(gpointer data, gpointer closure);
using GSourceFunc    = gboolean (*)(gpointer user_data);
using GdkPixbufDestroyNotify = void (*)(guchar* pixels, gpointer data);

enum {
    CAIRO_FORMAT_ARGB32   = 0,
    CAIRO_LINE_CAP_ROUND  = 1,

    GDK_2BUTTON_PRESS       = 5,

    GDK_EXPOSURE_MASK       = 1 << 1,
    GDK_POINTER_MOTION_MASK = 1 << 2,
    GDK_BUTTON_MOTION_MASK  = 1 << 4,
    GDK_BUTTON_PRESS_MASK   = 1 << 8,
    GDK_BUTTON_RELEASE_MASK = 1 << 9,
    GDK_KEY_PRESS_MASK      = 1 << 10,
    GDK_STRUCTURE_MASK      = 1 << 17,
    GDK_SCROLL_MASK         = 1 << 21,

    GDK_SHIFT_MASK          = 1 << 0,
    GDK_CONTROL_MASK        = 1 << 2,
    GDK_BUTTON1_MASK        = 1 << 8,
    GDK_BUTTON2_MASK        = 1 << 9,
    GDK_BUTTON3_MASK        = 1 << 10,

    GDK_SCROLL_UP           = 0,
    GDK_SCROLL_DOWN         = 1,
    GDK_SCROLL_LEFT         = 2,
    GDK_SCROLL_RIGHT        = 3,
    GDK_SCROLL_SMOOTH       = 4,

    GDK_COLORSPACE_RGB      = 0,
};

struct GtkApi {
    bool initialized = false;
    bool ok = false;
    bool is_gtk3 = false;

    // GLib / GObject
    guint    (*g_timeout_add)(guint interval, GSourceFunc function, gpointer data) = nullptr;
    guint    (*g_idle_add)(GSourceFunc function, gpointer data) = nullptr;
    gboolean (*g_source_remove)(guint tag) = nullptr;
    gulong   (*g_signal_connect_data)(gpointer instance, const gchar* detailed_signal,
                                      GCallback c_handler, gpointer data,
                                      GClosureNotify destroy_data, int connect_flags) = nullptr;
    void     (*g_object_set_data)(gpointer object, const gchar* key, gpointer data) = nullptr;
    gpointer (*g_object_get_data)(gpointer object, const gchar* key) = nullptr;
    void     (*g_object_unref)(gpointer object) = nullptr;
    gpointer (*g_object_class_find_property)(gpointer oclass, const gchar* property_name) = nullptr;
    gboolean (*g_type_check_instance_is_a)(GTypeInstance* instance, GType iface_type) = nullptr;

    // GTK
    GType        (*gtk_widget_get_type)(void) = nullptr;
    GtkWidget*   (*gtk_drawing_area_new)(void) = nullptr;
    void         (*gtk_container_add)(GtkContainer* container, GtkWidget* widget) = nullptr;
    void         (*gtk_widget_show)(GtkWidget* widget) = nullptr;
    void         (*gtk_widget_destroy)(GtkWidget* widget) = nullptr;
    void         (*gtk_widget_queue_draw)(GtkWidget* widget) = nullptr;
    void         (*gtk_widget_add_events)(GtkWidget* widget, gint events) = nullptr;
    void         (*gtk_widget_set_can_focus)(GtkWidget* widget, gboolean can_focus) = nullptr;
    void         (*gtk_widget_grab_focus)(GtkWidget* widget) = nullptr;
    void         (*gtk_widget_get_allocation)(GtkWidget* widget, GtkAllocation* allocation) = nullptr;
    GdkWindow*   (*gtk_widget_get_window)(GtkWidget* widget) = nullptr;
    void         (*gtk_widget_set_hexpand)(GtkWidget* widget, gboolean expand) = nullptr;
    void         (*gtk_widget_set_vexpand)(GtkWidget* widget, gboolean expand) = nullptr;
    GtkClipboard* (*gtk_clipboard_get)(GdkAtom selection) = nullptr;
    void         (*gtk_clipboard_set_image)(GtkClipboard* clipboard, GdkPixbuf* pixbuf) = nullptr;

    // GDK
    GdkAtom  (*gdk_atom_intern_static_string)(const gchar* atom_name) = nullptr;
    cairo_t* (*gdk_cairo_create)(GdkWindow* window) = nullptr;
    gboolean (*gdk_event_get_coords)(const void* event, gdouble* x_win, gdouble* y_win) = nullptr;
    gboolean (*gdk_event_get_state)(const void* event, guint* state) = nullptr;
    gboolean (*gdk_event_get_button)(const void* event, guint* button) = nullptr;
    int      (*gdk_event_get_event_type)(const void* event) = nullptr;
    gboolean (*gdk_event_get_scroll_direction)(const void* event, int* direction) = nullptr;
    gboolean (*gdk_event_get_scroll_deltas)(const void* event, gdouble* dx, gdouble* dy) = nullptr;
    gboolean (*gdk_event_get_keyval)(const void* event, guint* keyval) = nullptr;
    GdkPixbuf* (*gdk_pixbuf_new_from_data)(const guchar* data, int colorspace, gboolean has_alpha,
                                           int bits_per_sample, int width, int height, int rowstride,
                                           GdkPixbufDestroyNotify destroy_fn, gpointer destroy_fn_data) = nullptr;

    // Cairo
    cairo_surface_t* (*cairo_image_surface_create)(int format, int width, int height) = nullptr;
    unsigned char*   (*cairo_image_surface_get_data)(cairo_surface_t* surface) = nullptr;
    int              (*cairo_image_surface_get_stride)(cairo_surface_t* surface) = nullptr;
    int              (*cairo_image_surface_get_width)(cairo_surface_t* surface) = nullptr;
    int              (*cairo_image_surface_get_height)(cairo_surface_t* surface) = nullptr;
    void             (*cairo_surface_flush)(cairo_surface_t* surface) = nullptr;
    void             (*cairo_surface_mark_dirty)(cairo_surface_t* surface) = nullptr;
    void             (*cairo_surface_destroy)(cairo_surface_t* surface) = nullptr;
    void             (*cairo_destroy)(cairo_t* cr) = nullptr;
    void             (*cairo_save)(cairo_t* cr) = nullptr;
    void             (*cairo_restore)(cairo_t* cr) = nullptr;
    void             (*cairo_set_source_surface)(cairo_t* cr, cairo_surface_t* surface, double x, double y) = nullptr;
    void             (*cairo_paint)(cairo_t* cr) = nullptr;
    void             (*cairo_set_source_rgb)(cairo_t* cr, double r, double g, double b) = nullptr;
    void             (*cairo_set_source_rgba)(cairo_t* cr, double r, double g, double b, double a) = nullptr;
    void             (*cairo_set_line_width)(cairo_t* cr, double width) = nullptr;
    void             (*cairo_set_line_cap)(cairo_t* cr, int line_cap) = nullptr;
    void             (*cairo_move_to)(cairo_t* cr, double x, double y) = nullptr;
    void             (*cairo_line_to)(cairo_t* cr, double x, double y) = nullptr;
    void             (*cairo_arc)(cairo_t* cr, double xc, double yc, double radius, double a1, double a2) = nullptr;
    void             (*cairo_new_sub_path)(cairo_t* cr) = nullptr;
    void             (*cairo_close_path)(cairo_t* cr) = nullptr;
    void             (*cairo_fill)(cairo_t* cr) = nullptr;
    void             (*cairo_stroke)(cairo_t* cr) = nullptr;
    void             (*cairo_rectangle)(cairo_t* cr, double x, double y, double w, double h) = nullptr;

    // Pango / PangoCairo
    PangoLayout*          (*pango_cairo_create_layout)(cairo_t* cr) = nullptr;
    void                  (*pango_cairo_show_layout)(cairo_t* cr, PangoLayout* layout) = nullptr;
    PangoFontDescription* (*pango_font_description_from_string)(const char* str) = nullptr;
    void                  (*pango_font_description_free)(PangoFontDescription* desc) = nullptr;
    void                  (*pango_layout_set_font_description)(PangoLayout* layout, const PangoFontDescription* desc) = nullptr;
    void                  (*pango_layout_set_text)(PangoLayout* layout, const char* text, int length) = nullptr;
    void                  (*pango_layout_get_pixel_size)(PangoLayout* layout, int* width, int* height) = nullptr;

    bool init(void* sample_parent_widget) {
        if (initialized) return ok;
        initialized = true;

        auto sym = [](const char* name) -> void* {
            return dlsym(RTLD_DEFAULT, name);
        };

        // Ensure PangoCairo is loaded even if host app hasn't touched it yet
        if (!sym("pango_cairo_create_layout")) {
            dlopen("libpangocairo-1.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
            dlopen("libpango-1.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
            dlopen("libcairo.so.2", RTLD_LAZY | RTLD_GLOBAL);
            dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
        }
        // In standalone CLI test tools, load GTK2 if no GTK is present yet
        if (!sym("gtk_drawing_area_new")) {
            if (!dlopen("libgtk-x11-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL)) {
                dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
            }
        }

        #define LOAD_REQ(fn) do { \
            fn = reinterpret_cast<decltype(fn)>(sym(#fn)); \
            if (!fn) return (ok = false); \
        } while (0)

        #define LOAD_OPT(fn) do { \
            fn = reinterpret_cast<decltype(fn)>(sym(#fn)); \
        } while (0)

        LOAD_REQ(g_timeout_add);
        LOAD_REQ(g_idle_add);
        LOAD_REQ(g_source_remove);
        LOAD_REQ(g_signal_connect_data);
        LOAD_REQ(g_object_set_data);
        LOAD_REQ(g_object_get_data);
        LOAD_REQ(g_object_unref);
        LOAD_REQ(g_object_class_find_property);
        LOAD_REQ(g_type_check_instance_is_a);

        LOAD_REQ(gtk_widget_get_type);
        LOAD_REQ(gtk_drawing_area_new);
        LOAD_REQ(gtk_container_add);
        LOAD_REQ(gtk_widget_show);
        LOAD_REQ(gtk_widget_destroy);
        LOAD_REQ(gtk_widget_queue_draw);
        LOAD_REQ(gtk_widget_add_events);
        LOAD_REQ(gtk_widget_set_can_focus);
        LOAD_REQ(gtk_widget_grab_focus);
        LOAD_REQ(gtk_widget_get_allocation);
        LOAD_REQ(gtk_widget_get_window);
        LOAD_OPT(gtk_widget_set_hexpand);
        LOAD_OPT(gtk_widget_set_vexpand);
        LOAD_OPT(gtk_clipboard_get);
        LOAD_OPT(gtk_clipboard_set_image);

        LOAD_OPT(gdk_atom_intern_static_string);
        LOAD_OPT(gdk_cairo_create);
        LOAD_REQ(gdk_event_get_coords);
        LOAD_REQ(gdk_event_get_state);
        LOAD_OPT(gdk_event_get_button);
        LOAD_OPT(gdk_event_get_event_type);
        LOAD_OPT(gdk_event_get_scroll_direction);
        LOAD_OPT(gdk_event_get_scroll_deltas);
        LOAD_OPT(gdk_event_get_keyval);
        LOAD_OPT(gdk_pixbuf_new_from_data);

        LOAD_REQ(cairo_image_surface_create);
        LOAD_REQ(cairo_image_surface_get_data);
        LOAD_REQ(cairo_image_surface_get_stride);
        LOAD_REQ(cairo_image_surface_get_width);
        LOAD_REQ(cairo_image_surface_get_height);
        LOAD_REQ(cairo_surface_flush);
        LOAD_REQ(cairo_surface_mark_dirty);
        LOAD_REQ(cairo_surface_destroy);
        LOAD_REQ(cairo_destroy);
        LOAD_REQ(cairo_save);
        LOAD_REQ(cairo_restore);
        LOAD_REQ(cairo_set_source_surface);
        LOAD_REQ(cairo_paint);
        LOAD_REQ(cairo_set_source_rgb);
        LOAD_REQ(cairo_set_source_rgba);
        LOAD_REQ(cairo_set_line_width);
        LOAD_REQ(cairo_set_line_cap);
        LOAD_REQ(cairo_move_to);
        LOAD_REQ(cairo_line_to);
        LOAD_REQ(cairo_arc);
        LOAD_REQ(cairo_new_sub_path);
        LOAD_REQ(cairo_close_path);
        LOAD_REQ(cairo_fill);
        LOAD_REQ(cairo_stroke);
        LOAD_REQ(cairo_rectangle);

        LOAD_REQ(pango_cairo_create_layout);
        LOAD_REQ(pango_cairo_show_layout);
        LOAD_REQ(pango_font_description_from_string);
        LOAD_REQ(pango_font_description_free);
        LOAD_REQ(pango_layout_set_font_description);
        LOAD_REQ(pango_layout_set_text);
        LOAD_REQ(pango_layout_get_pixel_size);

        #undef LOAD_REQ
        #undef LOAD_OPT

        if (sample_parent_widget) {
            auto* inst = static_cast<GTypeInstance*>(sample_parent_widget);
            if (!g_type_check_instance_is_a(inst, gtk_widget_get_type())) {
                return (ok = false);
            }
            // GTK 3+ defines the 'expand' property on GtkWidget
            is_gtk3 = (g_object_class_find_property(inst->g_class, "expand") != nullptr);
        } else {
            is_gtk3 = (gtk_widget_set_hexpand != nullptr);
        }

        if (!is_gtk3 && !gdk_cairo_create) {
            return (ok = false);
        }
        return (ok = true);
    }
};

#endif /* WLX_GTK_SHIM_H */
