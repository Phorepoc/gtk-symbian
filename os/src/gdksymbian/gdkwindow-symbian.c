/* Copyright The Phorepoc Authors */
/* SPDX-License-Identifier: BSD-2-Clause */
/* gdkwindow-symbian.c -- windows of the Symbian backend. Only the root window and toplevels (and windows made native on request) have an implementation; every other window is
 * client-side and drawn by the GDK core into the toplevel's drawable. A native window is a rectangle of the display bitmap (the surface WSERV shows through the WSERV thread):
 * showing, hiding, moving and stacking toplevels is bookkeeping on that rectangle plus exposing what was uncovered. BSD-2-Clause (Phorepoc). */
#include "config.h"
#include <string.h>
#include "gdksymbian.h"
#include "gdkwindow.h"
#include "gdkwindowimpl.h"
#include "gdkprivate.h"
#include "gdkinternals.h"
#include "gdkregion.h"
#include "gdkpixmap.h"

GdkWindow *_gdk_root = NULL;
GdkWindow *_gdk_parent_root = NULL;
static cairo_surface_t *display_surface = NULL;
static GList *toplevel_stack = NULL;                 /* mapped native toplevels, bottom first */

cairo_surface_t *_gdk_symbian_display_surface (void) { return display_surface; }
GList *_gdk_symbian_toplevel_stack (void) { return toplevel_stack; }

typedef struct { gboolean dirty; GdkRectangle rect; } DirtyInfo;
#define WIMPL(w) ((GdkWindowImplSymbian *) GDK_WINDOW_OBJECT (w)->impl)
void _gdk_symbian_flush_dirty (void);
void _gdk_selection_window_destroyed (GdkWindow *window);

/* ---- native window ids: the id of a window is its pointer (it fits 32 bits on this ABI); used for client messages, selections and drag and drop ---- */
static GHashTable *window_table = NULL;
static void register_window (GdkWindow *w) { if (!window_table) window_table = g_hash_table_new (g_direct_hash, g_direct_equal); g_hash_table_insert (window_table, GUINT_TO_POINTER ((guint32) (gsize) w), w); }
static void unregister_window (GdkWindow *w) { if (window_table) g_hash_table_remove (window_table, GUINT_TO_POINTER ((guint32) (gsize) w)); }
GdkWindow *gdk_window_lookup_for_display (GdkDisplay *display, GdkNativeWindow anid) { (void) display; return window_table ? g_hash_table_lookup (window_table, GUINT_TO_POINTER ((guint32) anid)) : NULL; }
GdkWindow *gdk_window_lookup (GdkNativeWindow anid) { return gdk_window_lookup_for_display (NULL, anid); }

/* ---- the implementation class ---- */
static void gdk_window_impl_symbian_iface_init (GdkWindowImplIface *iface);
G_DEFINE_TYPE_WITH_CODE (GdkWindowImplSymbian, gdk_window_impl_symbian, GDK_TYPE_DRAWABLE_IMPL_SYMBIAN,
                         G_IMPLEMENT_INTERFACE (GDK_TYPE_WINDOW_IMPL, gdk_window_impl_symbian_iface_init))

static GHashTable *dirty_table = NULL;               /* GdkWindow* -> DirtyInfo* */

static void gdk_window_impl_symbian_init (GdkWindowImplSymbian *impl) { impl->event_mask = 0; impl->accept_focus = TRUE; impl->focus_on_map = TRUE; impl->decorations = GDK_DECOR_ALL; }

static void
gdk_window_impl_symbian_finalize (GObject *object)
{
  GdkWindowImplSymbian *impl = (GdkWindowImplSymbian *) object;
  if (impl->cursor) gdk_cursor_unref (impl->cursor);
  if (impl->properties) { g_hash_table_destroy (impl->properties); impl->properties = NULL; }
  g_free (impl->title); g_free (impl->icon_name); if (impl->icon_pixmap) g_object_unref (impl->icon_pixmap); if (impl->icon_mask) g_object_unref (impl->icon_mask);
  g_free (impl->role); g_free (impl->startup_id); g_list_foreach (impl->icon_list, (GFunc) g_object_unref, NULL); g_list_free (impl->icon_list);
  if (impl->shape) gdk_region_destroy (impl->shape);
  if (impl->input_shape) gdk_region_destroy (impl->input_shape);
  G_OBJECT_CLASS (gdk_window_impl_symbian_parent_class)->finalize (object);
}
static void gdk_window_impl_symbian_class_init (GdkWindowImplSymbianClass *c) { G_OBJECT_CLASS (c)->finalize = gdk_window_impl_symbian_finalize; }

/* ---- dirty rectangle bookkeeping (see gdkdrawable-symbian.c) ---- */
gboolean
_gdk_symbian_window_dirty (GdkWindow *win, GdkRectangle *r, gboolean add)
{
  DirtyInfo *d;
  if (!dirty_table) dirty_table = g_hash_table_new (g_direct_hash, g_direct_equal);
  d = g_hash_table_lookup (dirty_table, win);
  if (add) {
    gboolean was;
    if (!d) { d = g_new0 (DirtyInfo, 1); g_hash_table_insert (dirty_table, win, d); }
    was = d->dirty;
    if (!d->dirty) { d->rect = *r; d->dirty = TRUE; } else gdk_rectangle_union (&d->rect, r, &d->rect);
    return !was;
  }
  if (!d || !d->dirty) return FALSE;
  *r = d->rect; d->dirty = FALSE; return TRUE;
}

/* ---- a dialog's frame: what a window manager adds to a dialog -- the title above it, and the screen behind it dimmed. The toolkit's look is not known here: the program (or its
 * toolkit) hands in the function that paints the title bar with gdk_symbian_set_dialog_frame; without one a dialog stands as it is. The frame exists in the front bitmap only. ---- */
static gint frame_height = 0;
static GdkSymbianFrameDraw frame_draw = NULL;
static struct { gchar *title; gint width; cairo_surface_t *surface; } frame_bar;     /* the last title bar painted */

void gdk_symbian_set_dialog_frame (gint title_height, GdkSymbianFrameDraw draw) { frame_height = title_height; frame_draw = draw; }

gboolean
_gdk_symbian_has_frame (GdkWindow *window)
{
  GdkWindowImplSymbian *wi = WIMPL (window);
  return frame_draw && wi->type_hint == GDK_WINDOW_TYPE_HINT_DIALOG && !wi->override_redirect && !wi->drawable.argb && GDK_WINDOW_OBJECT (window)->window_type == GDK_WINDOW_TOPLEVEL;
}

/* the dialog with its title bar */
void
_gdk_symbian_frame_rect (GdkWindow *window, GdkRectangle *r)
{
  GdkWindowImplSymbian *wi = WIMPL (window); gint t = wi->title && *wi->title ? MIN (frame_height, wi->drawable.abs_y) : 0;
  r->x = wi->drawable.abs_x; r->y = wi->drawable.abs_y - t; r->width = wi->drawable.width; r->height = wi->drawable.height + t;
}

static void
present_frame (GList *link, const GdkRectangle *area)
{
  GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (_gdk_display); GdkWindowImplSymbian *wi = WIMPL (link->data); GdkRectangle f, own = { wi->drawable.abs_x, wi->drawable.abs_y, wi->drawable.width, wi->drawable.height };
  GdkRegion *vis = gdk_region_rectangle (area), *r; GdkRectangle *rects; gint n, k, x, y, bar; GList *m; const guchar *src = NULL; gint sstride = 0;
  _gdk_symbian_frame_rect (link->data, &f); bar = own.y - f.y;
  r = gdk_region_rectangle (&own); gdk_region_subtract (vis, r); gdk_region_destroy (r);
  for (m = link->next; m; m = m->next) {                                       /* the opaque windows above the dialog */
    GdkWindowImplSymbian *oi = WIMPL (m->data); GdkRectangle o = { oi->drawable.abs_x, oi->drawable.abs_y, oi->drawable.width, oi->drawable.height };
    if (oi->drawable.argb || !oi->mapped) continue;
    r = gdk_region_rectangle (&o); gdk_region_subtract (vis, r); gdk_region_destroy (r);
  }
  if (bar > 0) {
    if (!frame_bar.surface || frame_bar.width != f.width || strcmp (frame_bar.title, wi->title)) {
      cairo_t *cr;
      if (frame_bar.surface) cairo_surface_destroy (frame_bar.surface);
      g_free (frame_bar.title); frame_bar.title = g_strdup (wi->title); frame_bar.width = f.width;
      frame_bar.surface = cairo_image_surface_create (CAIRO_FORMAT_RGB24, f.width, frame_height);
      cr = cairo_create (frame_bar.surface); frame_draw (cr, f.width, frame_height, wi->title); cairo_destroy (cr); cairo_surface_flush (frame_bar.surface);
    }
    src = cairo_image_surface_get_data (frame_bar.surface); sstride = cairo_image_surface_get_stride (frame_bar.surface);
  }
  gdk_region_get_rectangles (vis, &rects, &n);
  for (k = 0; k < n; k++)
    for (y = rects[k].y; y < rects[k].y + rects[k].height; y++) {
      guint32 *dp = (guint32 *) (d->front + (gsize) y * d->stride);
      const gboolean in_bar = src && y >= f.y && y < own.y;
      for (x = rects[k].x; x < rects[k].x + rects[k].width; x++)
        if (in_bar && x >= f.x && x < f.x + f.width) dp[x] = *(const guint32 *) (src + (gsize) (y - f.y) * sstride + (gsize) (x - f.x) * 4) & 0x00ffffff;
        else dp[x] = (((dp[x] & 0x00ff00ff) * 90 >> 8) & 0x00ff00ff) | (((dp[x] & 0x0000ff00) * 90 >> 8) & 0x0000ff00);     /* 35 % */
    }
  g_free (rects); gdk_region_destroy (vis);
}
static void present_all (void) { _gdk_symbian_present_screen (0, 0, gdk_screen_get_width (_gdk_screen), gdk_screen_get_height (_gdk_screen)); }

/* A screen rectangle -> the screen. Opaque windows draw into the BACK buffer; the WSERV thread shows the FRONT bitmap. The rectangle is copied back -> front and the windows with per-pixel alpha
 * (their own ARGB surfaces, never part of the back buffer) are composited over it, bottom to top, only where no opaque window above them covers them. Nothing accumulates: the front is rebuilt
 * from the back buffer every time, so a translucent pixel is blended exactly once. */
void
_gdk_symbian_present_screen (gint x, gint y, gint w, gint h)
{
  GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (_gdk_display); GList *l, *m; gint row, sw = gdk_screen_get_width (_gdk_screen), sh = gdk_screen_get_height (_gdk_screen);
  gint x2 = MIN (x + w, sw), y2 = MIN (y + h, sh);
  x = MAX (x, 0); y = MAX (y, 0);
  if (x2 <= x || y2 <= y) return;
  { static int trace = -1; if (trace < 0) trace = g_getenv ("PHEGDK_TRACE_PRESENT") != NULL;
    if (trace) { GString *g = g_string_new (""); for (l = toplevel_stack; l; l = l->next) { GdkWindowImplSymbian *q = WIMPL (l->data); g_string_append_printf (g, " [%s%s %d,%d %dx%d]", q->drawable.argb ? "argb" : "opaque", q->mapped ? "" : " unmapped", q->drawable.abs_x, q->drawable.abs_y, q->drawable.width, q->drawable.height); }
      { gchar *m = g_strdup_printf ("[phegdk] present_screen %d,%d %dx%d; stack:%s", x, y, x2 - x, y2 - y, g->str); phe_log (m); g_free (m); } g_string_free (g, TRUE); } }
  for (row = y; row < y2; row++) memcpy (d->front + (gsize) row * d->stride + x * 4, d->pixels + (gsize) row * d->stride + x * 4, (x2 - x) * 4);
  for (l = toplevel_stack; l; l = l->next) {
    GdkWindowImplSymbian *wi = WIMPL (l->data); GdkRectangle a = { x, y, x2 - x, y2 - y }, b, i; GdkRegion *vis; GdkRectangle *rects; gint n, k; const guchar *src; gint sstride;
    if (wi->mapped && _gdk_symbian_has_frame (l->data)) present_frame (l, &a);
    if (!wi->drawable.argb || !wi->mapped || !wi->drawable.surface) continue;
    b.x = wi->drawable.abs_x; b.y = wi->drawable.abs_y; b.width = wi->drawable.width; b.height = wi->drawable.height;
    if (!gdk_rectangle_intersect (&a, &b, &i)) continue;
    vis = gdk_region_rectangle (&i);
    for (m = l->next; m; m = m->next) {                                        /* the opaque windows above it cover it */
      GdkWindowImplSymbian *oi = WIMPL (m->data); GdkRectangle ob, oc;
      if (oi->drawable.argb || !oi->mapped) continue;
      ob.x = oi->drawable.abs_x; ob.y = oi->drawable.abs_y; ob.width = oi->drawable.width; ob.height = oi->drawable.height;
      if (gdk_rectangle_intersect (&i, &ob, &oc)) { GdkRegion *r = gdk_region_rectangle (&oc); gdk_region_subtract (vis, r); gdk_region_destroy (r); }
    }
    cairo_surface_flush (wi->drawable.surface);
    src = cairo_image_surface_get_data (wi->drawable.surface); sstride = cairo_image_surface_get_stride (wi->drawable.surface);
    gdk_region_get_rectangles (vis, &rects, &n);
    { static int trace = -1; if (trace < 0) trace = g_getenv ("PHEGDK_TRACE_PRESENT") != NULL;
      if (trace) { gint cnt = 0, opaque = 0, qx, qy; for (qy = 0; qy < b.height; qy++) for (qx = 0; qx < b.width; qx++) { guint32 q = *(const guint32 *) (src + (gsize) qy * sstride + (gsize) qx * 4); if (q >> 24) cnt++; if ((q >> 24) == 255) opaque++; }
        { gchar *m = g_strdup_printf ("[phegdk] argb composite: window at %d,%d %dx%d, rect %d,%d %dx%d, %d visible rect(s), %d pixels with alpha, %d opaque, centre alpha %u", b.x, b.y, b.width, b.height, i.x, i.y, i.width, i.height, n, cnt, opaque, (unsigned) (*(const guint32 *) (src + (gsize) (b.height / 2) * sstride + (gsize) (b.width / 2) * 4) >> 24)); phe_log (m); g_free (m); } } }
    for (k = 0; k < n && src; k++) {
      gint py, px;
      for (py = rects[k].y; py < rects[k].y + rects[k].height; py++) for (px = rects[k].x; px < rects[k].x + rects[k].width; px++) {
        guint32 sp = *(const guint32 *) (src + (gsize) (py - b.y) * sstride + (gsize) (px - b.x) * 4);
        guint32 *dp = (guint32 *) (d->front + (gsize) py * d->stride + (gsize) px * 4);
        guint a8 = sp >> 24;
        if (a8 == 255) *dp = sp & 0x00ffffff;
        else if (a8) {                                                          /* premultiplied: result = source + destination * (1 - alpha) */
          guint32 dv = *dp, ia = 255 - a8;
          guint r = ((sp >> 16) & 255) + (((dv >> 16) & 255) * ia + 127) / 255, g = ((sp >> 8) & 255) + (((dv >> 8) & 255) * ia + 127) / 255, bl = (sp & 255) + ((dv & 255) * ia + 127) / 255;
          *dp = (MIN (r, 255u) << 16) | (MIN (g, 255u) << 8) | MIN (bl, 255u);
        }
      }
    }
    g_free (rects); gdk_region_destroy (vis);
  }
  phe_ws_present (x, y, x2 - x, y2 - y);
}

/* a window-relative rectangle of a native window -> the WSERV thread */
void
_gdk_symbian_present (GdkWindow *window, gint x, gint y, gint width, gint height)
{
  GdkWindowImplSymbian *impl = WIMPL (window); GdkScreen *screen = _gdk_screen;
  gint ax = impl->drawable.abs_x + x, ay = impl->drawable.abs_y + y, x2 = ax + width, y2 = ay + height;
  if (!impl->mapped && GDK_WINDOW_OBJECT (window)->window_type != GDK_WINDOW_ROOT) return;
  ax = MAX (ax, 0); ay = MAX (ay, 0); x2 = MIN (x2, gdk_screen_get_width (screen)); y2 = MIN (y2, gdk_screen_get_height (screen));
  if (x2 > ax && y2 > ay) {
    static int trace = -1;
    if (trace < 0) trace = g_getenv ("PHEGDK_TRACE_PRESENT") != NULL;
    if (trace) { gchar *m = g_strdup_printf ("[phegdk] present %d,%d %dx%d", ax, ay, x2 - ax, y2 - ay); phe_log (m); g_free (m); }
    _gdk_symbian_present_screen (ax, ay, x2 - ax, y2 - ay);
  }
}

/* ---- the root window ---- */
void
_gdk_windowing_window_init (GdkScreen *screen)
{
  GdkWindowObject *private; GdkWindowImplSymbian *impl; GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (_gdk_display);
  gint w = gdk_screen_get_width (screen), h = gdk_screen_get_height (screen);
  g_assert (_gdk_parent_root == NULL);
  display_surface = cairo_image_surface_create_for_data (d->pixels, CAIRO_FORMAT_RGB24, w, h, d->stride);
  _gdk_parent_root = g_object_new (GDK_TYPE_WINDOW, NULL);
  _gdk_root = _gdk_parent_root;
  private = GDK_WINDOW_OBJECT (_gdk_parent_root);
  impl = g_object_new (GDK_TYPE_WINDOW_IMPL_SYMBIAN, NULL);
  private->impl = GDK_DRAWABLE (impl); private->impl_window = private;
  impl->drawable.wrapper = GDK_DRAWABLE (private); impl->drawable.surface = cairo_surface_reference (display_surface);
  impl->drawable.abs_x = impl->drawable.abs_y = 0; impl->drawable.width = w; impl->drawable.height = h; impl->drawable.depth = 24;
  impl->drawable.colormap = g_object_ref (gdk_screen_get_system_colormap (screen));
  impl->mapped = TRUE;
  private->window_type = GDK_WINDOW_ROOT; private->viewable = TRUE; private->x = private->y = 0; private->abs_x = private->abs_y = 0;
  private->width = w; private->height = h; private->depth = 24; private->state = 0;
  private->input_only = FALSE;
  ((GdkScreenSymbian *) screen)->root = _gdk_parent_root; register_window (_gdk_parent_root);
  { cairo_t *cr = cairo_create (display_surface); cairo_set_source_rgb (cr, 0, 0, 0); cairo_paint (cr); cairo_destroy (cr); }    /* black root background */
}

/* ---- new native windows ---- */
void
_gdk_window_impl_new (GdkWindow *window, GdkWindow *real_parent, GdkScreen *screen, GdkVisual *visual, GdkEventMask event_mask, GdkWindowAttr *attributes, gint attributes_mask)
{
  GdkWindowObject *private = GDK_WINDOW_OBJECT (window), *parent_private = GDK_WINDOW_OBJECT (real_parent);
  GdkWindowImplSymbian *impl, *parent_impl = (GdkWindowImplSymbian *) parent_private->impl; GdkColormap *colormap;
  (void) screen;
  if (attributes->wclass != GDK_INPUT_OUTPUT && attributes->wclass != GDK_INPUT_ONLY) { g_warning ("_gdk_window_impl_new: unsupported window class"); _gdk_window_destroy (window, FALSE); return; }
  switch (private->window_type) {
    case GDK_WINDOW_TOPLEVEL: case GDK_WINDOW_DIALOG: case GDK_WINDOW_TEMP: case GDK_WINDOW_CHILD: break;
    default: g_warning ("_gdk_window_impl_new: unsupported window type %d", private->window_type); _gdk_window_destroy (window, FALSE); return;
  }
  impl = g_object_new (GDK_TYPE_WINDOW_IMPL_SYMBIAN, NULL);
  private->impl = GDK_DRAWABLE (impl); register_window (window);
  impl->drawable.wrapper = GDK_DRAWABLE (window); impl->drawable.surface = cairo_surface_reference (display_surface);
  impl->drawable.width = MAX (1, attributes->width); impl->drawable.height = MAX (1, attributes->height); impl->drawable.depth = 24;
  impl->drawable.abs_x = private->window_type == GDK_WINDOW_CHILD ? parent_impl->drawable.abs_x + private->x : private->x;
  impl->drawable.abs_y = private->window_type == GDK_WINDOW_CHILD ? parent_impl->drawable.abs_y + private->y : private->y;
  impl->event_mask = event_mask;
  if (attributes->wclass == GDK_INPUT_OUTPUT) {            /* an input-only window has no pixels, so no colormap of its own: it reports the one it inherits (gdkdrawable-symbian.c) */
    if ((attributes_mask & GDK_WA_COLORMAP) && attributes->colormap) colormap = attributes->colormap;
    else colormap = gdk_screen_get_system_colormap (_gdk_screen);
    if (private->window_type != GDK_WINDOW_CHILD && colormap->visual && colormap->visual->depth == 32) {      /* a window of the RGBA colormap: per-pixel alpha, its own ARGB surface */
      cairo_surface_destroy (impl->drawable.surface);
      impl->drawable.surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, impl->drawable.width, impl->drawable.height);
      impl->drawable.argb = TRUE; impl->drawable.depth = 32; private->depth = 32;
    } else if (colormap->visual && colormap->visual->depth == 32) {     /* a native child given the RGBA colormap (an applet's child windows inherit it): the same depth as its toplevel, or GDK drops the colormap (its depth check) */
      impl->drawable.depth = 32; private->depth = 32;
    }
    gdk_drawable_set_colormap (GDK_DRAWABLE (impl), colormap);        /* the implementation's own: the window-level call would ask for a native window (impl_window is not set until we return) */
  }
  (void) visual;
  if ((attributes_mask & GDK_WA_CURSOR) && attributes->cursor) gdk_window_set_cursor (window, attributes->cursor);
  if (private->window_type == GDK_WINDOW_TOPLEVEL && attributes->wclass == GDK_INPUT_OUTPUT && (attributes_mask & GDK_WA_TITLE) && attributes->title) gdk_window_set_title (window, attributes->title);   /* the title a toolkit creates the window with */
  if (private->window_type == GDK_WINDOW_TOPLEVEL) {          /* like the X11 backend: every toplevel announces the protocols it takes part in */
    GdkAtom protocols[3];
    protocols[0] = gdk_atom_intern_static_string ("WM_DELETE_WINDOW"); protocols[1] = gdk_atom_intern_static_string ("WM_TAKE_FOCUS"); protocols[2] = gdk_atom_intern_static_string ("_NET_WM_PING");
    gdk_property_change (window, gdk_atom_intern_static_string ("WM_PROTOCOLS"), gdk_atom_intern_static_string ("ATOM"), 32, GDK_PROP_MODE_REPLACE, (const guchar *) protocols, 3);
  }
}

/* ---- repainting what a toplevel uncovered: the root background, then the windows below ---- */
static void
repaint_area (gint x, gint y, gint w, gint h, GdkWindow *except)
{
  GList *l; cairo_t *cr = cairo_create (display_surface);
  cairo_rectangle (cr, x, y, w, h); cairo_set_source_rgb (cr, 0, 0, 0); cairo_fill (cr); cairo_destroy (cr);
  for (l = toplevel_stack; l; l = l->next) {
    GdkWindowImplSymbian *wi = WIMPL (l->data); GdkRectangle a = { x, y, w, h }, b = { wi->drawable.abs_x, wi->drawable.abs_y, wi->drawable.width, wi->drawable.height }, i;
    if (l->data == except || !gdk_rectangle_intersect (&a, &b, &i)) continue;
    i.x -= b.x; i.y -= b.y; gdk_window_invalidate_rect (l->data, &i, TRUE);
  }
  _gdk_symbian_present_screen (MAX (x, 0), MAX (y, 0), w, h);
}

static gboolean
expose_idle (gpointer data)
{
  GdkWindow *w = data;
  if (!GDK_WINDOW_DESTROYED (w) && WIMPL (w)->mapped) {
    gdk_window_invalidate_rect (w, NULL, TRUE);
    if (_gdk_symbian_has_frame (w)) { gdk_window_process_updates (w, TRUE); present_all (); }      /* the dialog with its content, its title and the dimmed screen at once */
  }
  g_object_unref (w);
  return FALSE;
}

/* ---- stacking: layers (keep above / below) and transients ---- */
static void
stack_insert_in_layer (GdkWindow *window, gboolean top)
{
  gint layer = WIMPL (window)->layer; GList *l, *at = NULL;
  toplevel_stack = g_list_remove (toplevel_stack, window);
  if (top) { for (l = toplevel_stack; l; l = l->next) if (WIMPL (l->data)->layer > layer) { at = l; break; } }        /* before the first window of a higher layer */
  else { for (l = toplevel_stack; l; l = l->next) if (WIMPL (l->data)->layer >= layer) { at = l; break; } }          /* before the first window of its own layer */
  toplevel_stack = g_list_insert_before (toplevel_stack, at, window);
}

void
_gdk_symbian_stack_raise (GdkWindow *window)
{
  GList *l, *copy;
  stack_insert_in_layer (window, TRUE);
  copy = g_list_copy (toplevel_stack);                                   /* the transients of a raised window stay above it */
  for (l = copy; l; l = l->next) if (l->data != window && WIMPL (l->data)->transient_for == window) _gdk_symbian_stack_raise (l->data);
  g_list_free (copy);
}
void _gdk_symbian_stack_lower (GdkWindow *window) { stack_insert_in_layer (window, FALSE); }

/* a MAP / UNMAP event for a native window that selected structure events (what a window server's MapNotify / UnmapNotify is) */
static void
queue_map_event (GdkWindow *window, gboolean map)
{
  GdkEvent *ev;
  if (!(WIMPL (window)->event_mask & GDK_STRUCTURE_MASK)) return;
  ev = gdk_event_new (map ? GDK_MAP : GDK_UNMAP); ev->any.window = g_object_ref (window); ev->any.send_event = FALSE;
  gdk_event_put (ev); gdk_event_free (ev);
}

/* ---- GdkWindowImplIface ---- */
/* window placement policy of the window manager this backend is: a window whose _NET_WM_WINDOW_TYPE is the Hildon application menu goes to the top of the screen (its own size request is the
 * screen width) */
static gboolean
is_hildon_app_menu (GdkWindow *window)
{
  GdkAtom type; gint fmt = 0, len = 0, i; guchar *data = NULL; gboolean r = FALSE; GdkAtom want = gdk_atom_intern_static_string ("_HILDON_WM_WINDOW_TYPE_APP_MENU");
  if (!gdk_property_get (window, gdk_atom_intern_static_string ("_NET_WM_WINDOW_TYPE"), GDK_NONE, 0, 64, FALSE, &type, &fmt, &len, &data)) return FALSE;
  if (fmt == 32) for (i = 0; i + (gint) sizeof (glong) <= len; i += sizeof (glong)) if (*(glong *) (data + i) == (glong) GPOINTER_TO_UINT (want)) r = TRUE;
  g_free (data);
  return r;
}

static void impl_move_resize (GdkWindow *window, gboolean with_move, gint x, gint y, gint width, gint height);

static void
impl_show (GdkWindow *window, gboolean already_mapped)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  (void) already_mapped;
  if (GDK_WINDOW_OBJECT (window)->window_type == GDK_WINDOW_TOPLEVEL && is_hildon_app_menu (window)) impl_move_resize (window, TRUE, 0, 0, -1, -1);
  else if (GDK_WINDOW_OBJECT (window)->window_type == GDK_WINDOW_TOPLEVEL && impl->type_hint == GDK_WINDOW_TYPE_HINT_DIALOG) {
    /* a dialog of a phone is as wide as the screen and centred on it vertically (what the toolkit's own layout expects of the window manager) */
    gint sw = gdk_screen_get_width (_gdk_screen), sh = gdk_screen_get_height (_gdk_screen), h = impl->drawable.height;
    impl_move_resize (window, TRUE, 0, MAX (0, _gdk_symbian_has_frame (window) ? sh - h : (sh - h) / 2), sw, h);        /* (with a frame: at the bottom, as Hildon's window manager has it) */
  }
  impl->mapped = TRUE;
  if (GDK_WINDOW_OBJECT (window)->window_type != GDK_WINDOW_CHILD) _gdk_symbian_stack_raise (window);
  queue_map_event (window, TRUE);
  gdk_threads_add_idle_full (GDK_PRIORITY_REDRAW - 1, expose_idle, g_object_ref (window), NULL);     /* a newly mapped window gets its first expose */
}

static void
impl_hide (GdkWindow *window)
{
  GdkWindowImplSymbian *impl = WIMPL (window); gint x = impl->drawable.abs_x, y = impl->drawable.abs_y, w = impl->drawable.width, h = impl->drawable.height;
  impl->mapped = FALSE; queue_map_event (window, FALSE);
  if (g_list_find (toplevel_stack, window)) {
    toplevel_stack = g_list_remove (toplevel_stack, window); repaint_area (x, y, w, h, window);
    if (_gdk_symbian_has_frame (window)) present_all ();                 /* its title and the dimming go with it */
  }
}
static void impl_withdraw (GdkWindow *window) { impl_hide (window); }

static void
impl_raise (GdkWindow *window)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (!g_list_find (toplevel_stack, window)) return;
  _gdk_symbian_stack_raise (window);
  if (impl->mapped) gdk_window_invalidate_rect (window, NULL, TRUE);
}

static void
impl_lower (GdkWindow *window)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (!g_list_find (toplevel_stack, window)) return;
  _gdk_symbian_stack_lower (window);
  repaint_area (impl->drawable.abs_x, impl->drawable.abs_y, impl->drawable.width, impl->drawable.height, NULL);    /* whatever was below shows again, in stack order */
}

/* native child windows are not stacked among their siblings: the GDK core paints non-native windows in order, and a native child shares the bitmap */
static void impl_restack_under (GdkWindow *window, GList *native_siblings) { (void) window; (void) native_siblings; }

static void
impl_restack_toplevel (GdkWindow *window, GdkWindow *sibling, gboolean above)
{
  GList *sl;
  if (!g_list_find (toplevel_stack, window)) return;
  toplevel_stack = g_list_remove (toplevel_stack, window);
  sl = g_list_find (toplevel_stack, sibling);
  if (!sl) toplevel_stack = above ? g_list_append (toplevel_stack, window) : g_list_prepend (toplevel_stack, window);
  else toplevel_stack = g_list_insert_before (toplevel_stack, above ? sl->next : sl, window);
  if (WIMPL (window)->mapped) gdk_window_invalidate_rect (window, NULL, TRUE);
}

static void
impl_move_resize (GdkWindow *window, gboolean with_move, gint x, gint y, gint width, gint height)
{
  GdkWindowObject *private = GDK_WINDOW_OBJECT (window); GdkWindowImplSymbian *impl = WIMPL (window);
  gint ox = impl->drawable.abs_x, oy = impl->drawable.abs_y, ow = impl->drawable.width, oh = impl->drawable.height;
  gboolean toplevel = private->parent == NULL || GDK_WINDOW_TYPE (private->parent) == GDK_WINDOW_ROOT;
  if (impl->mapped && toplevel && height > 0 && _gdk_symbian_has_frame (window)) { with_move = TRUE; x = ox; y = MAX (0, gdk_screen_get_height (_gdk_screen) - height); }      /* a dialog that grows stays at the bottom */
  if (with_move) {
    private->x = x; private->y = y;
    if (toplevel) { impl->drawable.abs_x = x; impl->drawable.abs_y = y; }
    else { GdkWindowImplSymbian *pi = (GdkWindowImplSymbian *) private->parent->impl; impl->drawable.abs_x = pi->drawable.abs_x + x; impl->drawable.abs_y = pi->drawable.abs_y + y; }
  }
  if (!(width < 0 && height < 0)) {
    gint w = MAX (1, width), h = MAX (1, height);
    if (impl->geom_mask & GDK_HINT_MIN_SIZE) { w = MAX (w, impl->geometry.min_width); h = MAX (h, impl->geometry.min_height); }
    if (impl->geom_mask & GDK_HINT_MAX_SIZE) { w = MIN (w, impl->geometry.max_width); h = MIN (h, impl->geometry.max_height); }
    if (impl->geom_mask & GDK_HINT_RESIZE_INC) {                      /* sizes are base + n * increment */
      gint bw = (impl->geom_mask & GDK_HINT_BASE_SIZE) ? impl->geometry.base_width : 0, bh = (impl->geom_mask & GDK_HINT_BASE_SIZE) ? impl->geometry.base_height : 0;
      if (impl->geometry.width_inc > 1 && w > bw) w = bw + ((w - bw) / impl->geometry.width_inc) * impl->geometry.width_inc;
      if (impl->geometry.height_inc > 1 && h > bh) h = bh + ((h - bh) / impl->geometry.height_inc) * impl->geometry.height_inc;
    }
    private->width = impl->drawable.width = w; private->height = impl->drawable.height = h;
    if (impl->drawable.argb && (w != ow || h != oh)) {                                   /* the content of an ARGB window is its own surface: a new size is a new, transparent surface (the core exposes it) */
      cairo_surface_destroy (impl->drawable.surface); impl->drawable.surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
    }
  }
  if (impl->mapped && toplevel) {                /* what the window no longer covers; the core exposes the new / enlarged area of this window */
    const gint nw = impl->drawable.width, nh = impl->drawable.height;
    if (ox != impl->drawable.abs_x || oy != impl->drawable.abs_y || impl->drawable.argb) repaint_area (ox, oy, ow, oh, window);
    else {                                       /* only another size: what stays covered keeps its pixels (toolkits do not draw it again) */
      if (nw < ow) repaint_area (ox + nw, oy, ow - nw, oh, window);
      if (nh < oh) repaint_area (ox, oy + nh, MIN (ow, nw), oh - nh, window);
    }
  }
  if (impl->mapped && impl->drawable.argb) _gdk_symbian_present_screen (impl->drawable.abs_x, impl->drawable.abs_y, impl->drawable.width, impl->drawable.height);   /* an ARGB window keeps its pixels: show it where it is now */
  if (with_move || !(width < 0 && height < 0)) {
    GdkEvent *ev = gdk_event_new (GDK_CONFIGURE);
    ev->configure.window = g_object_ref (window); ev->configure.send_event = TRUE;
    ev->configure.x = private->x; ev->configure.y = private->y; ev->configure.width = private->width; ev->configure.height = private->height;
    gdk_event_put (ev); gdk_event_free (ev);
  }
}

/* the background is painted by the core (supports_native_bg is FALSE): nothing to set natively */
static void impl_set_background (GdkWindow *window, const GdkColor *color) { (void) window; (void) color; }
static void impl_set_back_pixmap (GdkWindow *window, GdkPixmap *pixmap) { (void) window; (void) pixmap; }
static GdkEventMask impl_get_events (GdkWindow *window) { return WIMPL (window)->event_mask; }
static void impl_set_events (GdkWindow *window, GdkEventMask mask) { WIMPL (window)->event_mask = mask; }

/* reparenting changes the window server hierarchy: here only toplevel <-> child of another native window is meaningful, and it is a change of the origin */
static gboolean
impl_reparent (GdkWindow *window, GdkWindow *new_parent, gint x, gint y)
{
  GdkWindowObject *private = GDK_WINDOW_OBJECT (window), *pp = GDK_WINDOW_OBJECT (new_parent); GdkWindowImplSymbian *impl = WIMPL (window);
  gboolean root = GDK_WINDOW_TYPE (new_parent) == GDK_WINDOW_ROOT;
  if (root) { impl->drawable.abs_x = x; impl->drawable.abs_y = y; }
  else { GdkWindowImplSymbian *pi = (GdkWindowImplSymbian *) pp->impl; impl->drawable.abs_x = pi->drawable.abs_x + x; impl->drawable.abs_y = pi->drawable.abs_y + y; }
  private->x = x; private->y = y;
  return root;                       /* TRUE: the window is now a toplevel */
}

/* a native window is cleared by the backend (a window server clears to the window background itself): the region is filled with the background the window specified, the one of
 * the nearest ancestor that has its own when it is parent-relative, a tiled pixmap or the background colour; none when the window has no background at all */
extern gboolean _gdk_symbian_window_dirty (GdkWindow *win, GdkRectangle *r, gboolean add);
static void
impl_clear_region (GdkWindow *window, GdkRegion *region, gboolean send_expose)
{
  GdkWindowObject *private = GDK_WINDOW_OBJECT (window), *bgw = private; GdkWindowImplSymbian *impl = WIMPL (window); gint ox = 0, oy = 0;
  if (GDK_WINDOW_DESTROYED (window) || private->input_only) return;
  while (bgw->bg_pixmap == GDK_PARENT_RELATIVE_BG && bgw->parent && GDK_WINDOW_OBJECT (bgw->parent)->window_type != GDK_WINDOW_ROOT) { ox += bgw->x; oy += bgw->y; bgw = GDK_WINDOW_OBJECT (bgw->parent); }
  gboolean real_bg = bgw->bg_pixmap != NULL && bgw->bg_pixmap != GDK_NO_BG && bgw->bg_pixmap != GDK_PARENT_RELATIVE_BG;       /* a pixmap background */
  if (impl->drawable.argb ? real_bg : (bgw->bg_pixmap != GDK_NO_BG && bgw->bg_pixmap != GDK_PARENT_RELATIVE_BG)) {
    cairo_t *cr = cairo_create (impl->drawable.surface); GdkRectangle box;
    cairo_translate (cr, SURF_X (&impl->drawable), SURF_Y (&impl->drawable));
    gdk_cairo_region (cr, region); cairo_clip (cr);
    if (bgw->bg_pixmap) { gdk_cairo_set_source_pixmap (cr, bgw->bg_pixmap, -ox, -oy); cairo_pattern_set_extend (cairo_get_source (cr), CAIRO_EXTEND_REPEAT); }
    else gdk_cairo_set_source_color (cr, &bgw->bg_color);
    cairo_paint (cr); cairo_destroy (cr);
    gdk_region_get_clipbox (region, &box); _gdk_symbian_window_dirty (window, &box, TRUE);
  }
  if (impl->drawable.argb && !real_bg) {                     /* (a background colour has no alpha: on X the server fills it as a pixel of alpha 0 on a 32-bit visual)                 /* an ARGB window without a background: the cleared area is transparent (alpha 0), as the server leaves it on X */
    cairo_t *cr = cairo_create (impl->drawable.surface); GdkRectangle box;
    cairo_translate (cr, SURF_X (&impl->drawable), SURF_Y (&impl->drawable)); gdk_cairo_region (cr, region); cairo_clip (cr);
    cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR); cairo_paint (cr); cairo_destroy (cr);
    gdk_region_get_clipbox (region, &box); _gdk_symbian_window_dirty (window, &box, TRUE);
  }
  if (send_expose) gdk_window_invalidate_region (window, region, FALSE);
}

static void impl_set_cursor (GdkWindow *window, GdkCursor *cursor)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (cursor) gdk_cursor_ref (cursor);
  if (impl->cursor) gdk_cursor_unref (impl->cursor);
  impl->cursor = cursor;
}

static void
impl_get_geometry (GdkWindow *window, gint *x, gint *y, gint *width, gint *height, gint *depth)
{
  GdkWindowObject *private = GDK_WINDOW_OBJECT (window);
  if (GDK_WINDOW_DESTROYED (window)) return;
  if (x) *x = private->x; if (y) *y = private->y; if (width) *width = private->width; if (height) *height = private->height; if (depth) *depth = private->depth;
}

static gint
impl_get_root_coords (GdkWindow *window, gint x, gint y, gint *root_x, gint *root_y)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (root_x) *root_x = x + impl->drawable.abs_x; if (root_y) *root_y = y + impl->drawable.abs_y; return TRUE;
}
static gint impl_get_deskrelative_origin (GdkWindow *window, gint *x, gint *y) { return impl_get_root_coords (window, 0, 0, x, y); }

static gboolean
impl_get_pointer (GdkWindow *window, gint *x, gint *y, GdkModifierType *mask)
{
  GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (_gdk_display); GdkWindowImplSymbian *impl = WIMPL (window);
  if (x) *x = d->pointer_x - impl->drawable.abs_x; if (y) *y = d->pointer_y - impl->drawable.abs_y; if (mask) *mask = d->pointer_state;
  return d->pointer_x >= impl->drawable.abs_x && d->pointer_y >= impl->drawable.abs_y && d->pointer_x < impl->drawable.abs_x + impl->drawable.width && d->pointer_y < impl->drawable.abs_y + impl->drawable.height;
}

/* WSERV windows are rectangular: a shape is kept (for gdk_window_get_shape bookkeeping) but cannot change what the server shows */
static void
impl_shape_combine_region (GdkWindow *window, const GdkRegion *shape, gint ox, gint oy)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (impl->shape) { gdk_region_destroy (impl->shape); impl->shape = NULL; }
  if (shape) { impl->shape = gdk_region_copy (shape); gdk_region_offset (impl->shape, ox, oy); }
}
static void
impl_input_shape_combine_region (GdkWindow *window, const GdkRegion *shape, gint ox, gint oy)
{
  GdkWindowImplSymbian *impl = WIMPL (window);
  if (impl->input_shape) { gdk_region_destroy (impl->input_shape); impl->input_shape = NULL; }
  if (shape) { impl->input_shape = gdk_region_copy (shape); gdk_region_offset (impl->input_shape, ox, oy); }
}

/* does a pointer event at (wx, wy) of the window hit it? An explicit input shape decides; otherwise an ARGB window is hit only where it is not fully transparent (a tap on a transparent pixel goes to the window below) */
static gboolean
window_hit (GdkWindowImplSymbian *wi, gint wx, gint wy)
{
  if (wi->input_shape) return gdk_region_point_in (wi->input_shape, wx, wy);
  if (wi->drawable.argb && wi->drawable.surface && wx >= 0 && wy >= 0 && wx < wi->drawable.width && wy < wi->drawable.height
      && cairo_image_surface_get_width (wi->drawable.surface) > wx && cairo_image_surface_get_height (wi->drawable.surface) > wy) {
    const guint32 *p; cairo_surface_flush (wi->drawable.surface);
    p = (const guint32 *) (cairo_image_surface_get_data (wi->drawable.surface) + wy * cairo_image_surface_get_stride (wi->drawable.surface));
    return (p[wx] >> 24) != 0;
  }
  return TRUE;
}
static gboolean impl_set_static_gravities (GdkWindow *window, gboolean use_static) { (void) window; (void) use_static; return FALSE; }   /* not supported: the core then does the moves itself */
static gboolean impl_queue_antiexpose (GdkWindow *window, GdkRegion *update_area) { (void) window; (void) update_area; return FALSE; }       /* no server-side expose to avoid */
static void impl_queue_translation (GdkWindow *window, GdkGC *gc, GdkRegion *area, gint dx, gint dy) { (void) window; (void) gc; (void) area; (void) dx; (void) dy; }   /* copies are synchronous */

static void
impl_destroy (GdkWindow *window, gboolean recursing, gboolean foreign_destroy)
{
  GdkWindowImplSymbian *impl = WIMPL (window); gint x = impl->drawable.abs_x, y = impl->drawable.abs_y, w = impl->drawable.width, h = impl->drawable.height; gboolean was = g_list_find (toplevel_stack, window) != NULL;
  (void) foreign_destroy;
  toplevel_stack = g_list_remove (toplevel_stack, window); unregister_window (window); _gdk_selection_window_destroyed (window);
  if (dirty_table) { gpointer d = g_hash_table_lookup (dirty_table, window); if (d) { g_hash_table_remove (dirty_table, window); g_free (d); } }
  if (was && !recursing) repaint_area (x, y, w, h, window);
  impl->mapped = FALSE;
}
static void impl_input_window_destroy (GdkWindow *window) { (void) window; }
static void impl_input_window_crossing (GdkWindow *window, gboolean enter) { (void) window; (void) enter; }

static void
gdk_window_impl_symbian_iface_init (GdkWindowImplIface *iface)
{
  iface->show = impl_show; iface->hide = impl_hide; iface->withdraw = impl_withdraw; iface->raise = impl_raise; iface->lower = impl_lower;
  iface->restack_under = impl_restack_under; iface->restack_toplevel = impl_restack_toplevel; iface->move_resize = impl_move_resize;
  iface->set_background = impl_set_background; iface->set_back_pixmap = impl_set_back_pixmap; iface->get_events = impl_get_events; iface->set_events = impl_set_events;
  iface->reparent = impl_reparent; iface->clear_region = impl_clear_region; iface->set_cursor = impl_set_cursor; iface->get_geometry = impl_get_geometry;
  iface->get_root_coords = impl_get_root_coords; iface->get_deskrelative_origin = impl_get_deskrelative_origin; iface->get_pointer = impl_get_pointer;
  iface->shape_combine_region = impl_shape_combine_region; iface->input_shape_combine_region = impl_input_shape_combine_region;
  iface->set_static_gravities = impl_set_static_gravities; iface->queue_antiexpose = impl_queue_antiexpose; iface->queue_translation = impl_queue_translation;
  iface->destroy = impl_destroy; iface->input_window_destroy = impl_input_window_destroy; iface->input_window_crossing = impl_input_window_crossing;
  iface->supports_native_bg = FALSE;
}

/* ---- _gdk_windowing_* of gdkinternals.h that concern windows ---- */
void _gdk_windowing_before_process_all_updates (void) { }
void _gdk_windowing_after_process_all_updates (void) { _gdk_symbian_flush_dirty (); }       /* everything painted in this update cycle goes to the window server now */
/* The mechanism for the dirty rectangle of direct cairo drawing: while GDK exposes a region of a window (this function is the only entry for it), everything an expose handler draws lies inside that
 * region, so the surface request made during it (gdkdrawable-symbian.c, window_ref_cairo_surface_marking) marks exactly the clip box of the region, in the coordinates of the native window.
 * (cairo's surface observer was considered: its callbacks carry no extents, only the surface.) Outside an expose nothing bounds the drawing and the whole window is marked. */
static gboolean expose_active = FALSE; static GdkRectangle expose_box;
gboolean _gdk_symbian_expose_box (GdkRectangle *box) { if (expose_active) *box = expose_box; return expose_active; }

void
_gdk_windowing_window_process_updates_recurse (GdkWindow *window, GdkRegion *region)
{
  gboolean old_active = expose_active; GdkRectangle old_box = expose_box, box; GdkWindowObject *p = GDK_WINDOW_OBJECT (window);
  gdk_region_get_clipbox (region, &box);
  box.x += p->abs_x; box.y += p->abs_y;                      /* the region is in @window's coordinates, the dirty rectangles in those of its native window */
  { static int trace = -1; if (trace < 0) trace = g_getenv ("PHEGDK_TRACE_PRESENT") != NULL;
    if (trace) { gpointer ud = NULL; gchar *m; gdk_window_get_user_data (window, &ud);
      m = g_strdup_printf ("[phegdk] expose: %s %p box %d,%d %dx%d (native coordinates)", ud ? G_OBJECT_TYPE_NAME (ud) : "?", (void *) window, box.x, box.y, box.width, box.height); phe_log (m); g_free (m); } }
  if (old_active) gdk_rectangle_union (&old_box, &box, &box);
  if (WIMPL (window)->drawable.argb) impl_clear_region (window, region, FALSE);      /* exposed area of a background-less ARGB window: transparent before the Expose */
  expose_box = box; expose_active = TRUE;
  _gdk_window_process_updates_recurse (window, region);
  expose_active = old_active; expose_box = old_box;
}
void _gdk_windowing_window_beep (GdkWindow *window) { (void) window; gdk_display_beep (_gdk_display); }
void _gdk_windowing_window_destroy_foreign (GdkWindow *window) { (void) window; }          /* there are no foreign windows */
GdkWindow *gdk_window_foreign_new_for_display (GdkDisplay *display, GdkNativeWindow anid) { (void) display; (void) anid; return NULL; }   /* a window of another process cannot be wrapped here */
GdkRegion *_gdk_windowing_window_get_shape (GdkWindow *window) { GdkWindowImplSymbian *impl = WIMPL (window); return impl->shape ? gdk_region_copy (impl->shape) : NULL; }
GdkRegion *_gdk_windowing_window_get_input_shape (GdkWindow *window) { GdkWindowImplSymbian *impl = WIMPL (window); return impl->input_shape ? gdk_region_copy (impl->input_shape) : NULL; }

GdkRegion *
_gdk_windowing_get_shape_for_mask (GdkBitmap *mask)
{
  GdkRegion *region = gdk_region_new (); GdkDrawableImplSymbian *impl; cairo_surface_t *s; guchar *p; gint stride, w, h, x, y;
  impl = GDK_DRAWABLE_IMPL_SYMBIAN (GDK_PIXMAP_OBJECT (mask)->impl); s = impl->surface; w = impl->width; h = impl->height;
  cairo_surface_flush (s); p = cairo_image_surface_get_data (s); stride = cairo_image_surface_get_stride (s);
  for (y = 0; y < h; y++) {
    for (x = 0; x < w; ) {
      gint x0;
      while (x < w && !p[y * stride + x]) x++;
      x0 = x;
      while (x < w && p[y * stride + x]) x++;
      if (x > x0) { GdkRectangle r = { x0, y, x - x0, 1 }; gdk_region_union_with_rect (region, &r); }
    }
  }
  return region;
}

void
_gdk_windowing_get_pointer (GdkDisplay *display, GdkScreen **screen, gint *x, gint *y, GdkModifierType *mask)
{
  GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (display);
  if (screen) *screen = d->screen; if (x) *x = d->pointer_x; if (y) *y = d->pointer_y; if (mask) *mask = d->pointer_state;
}

GdkWindow *
_gdk_windowing_window_at_pointer (GdkDisplay *display, gint *win_x, gint *win_y, GdkModifierType *mask, gboolean get_toplevel)
{
  GdkDisplaySymbian *d = GDK_DISPLAY_SYMBIAN (display); GList *l; GdkWindow *found = NULL; gint rx = d->pointer_x, ry = d->pointer_y, wx = rx, wy = ry;
  for (l = g_list_last (toplevel_stack); l; l = l->prev) {                    /* topmost first */
    GdkWindowImplSymbian *wi = WIMPL (l->data);
    if (rx >= wi->drawable.abs_x && ry >= wi->drawable.abs_y && rx < wi->drawable.abs_x + wi->drawable.width && ry < wi->drawable.abs_y + wi->drawable.height
        && window_hit (wi, rx - wi->drawable.abs_x, ry - wi->drawable.abs_y)) {
      found = l->data; wx = rx - wi->drawable.abs_x; wy = ry - wi->drawable.abs_y; break;
    }
  }
  if (!found) { found = _gdk_parent_root; wx = rx; wy = ry; }
  else if (!get_toplevel) { gint fx, fy; GdkWindow *c = _gdk_window_find_descendant_at (found, wx, wy, &fx, &fy); if (c) { found = c; wx = fx; wy = fy; } }
  if (win_x) *win_x = wx; if (win_y) *win_y = wy; if (mask) *mask = d->pointer_state;
  return found;
}

GdkGrabStatus
_gdk_windowing_pointer_grab (GdkWindow *window, GdkWindow *native, gboolean owner_events, GdkEventMask event_mask, GdkWindow *confine_to, GdkCursor *cursor, guint32 time)
{
  /* nobody else shares the pointer: the grab is GDK's routing of events to @window (done by the core from the display's grab list) */
  (void) window; (void) native; (void) owner_events; (void) event_mask; (void) confine_to; (void) time;
  if (cursor) gdk_window_set_cursor (native ? native : window, cursor);
  return GDK_GRAB_SUCCESS;
}

cairo_surface_t *
_gdk_windowing_create_cairo_surface (GdkDrawable *drawable, gint width, gint height)
{
  /* called with the implementation of a window by gdk_window_create_cairo_surface: the surface the window draws on directly */
  return GDK_DRAWABLE_GET_CLASS (drawable)->create_cairo_surface (drawable, width, height);
}
void _gdk_windowing_set_cairo_surface_size (cairo_surface_t *surface, gint width, gint height) { (void) surface; (void) width; (void) height; }   /* image surfaces have a fixed size: the drawable's resize makes a new view */
