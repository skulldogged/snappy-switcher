#ifndef PREVIEWS_H
#define PREVIEWS_H

#include "data.h"

#include <cairo/cairo.h>
#include <stdbool.h>
#include <wayland-client.h>

struct hyprland_toplevel_export_manager_v1;

void previews_init(struct hyprland_toplevel_export_manager_v1 *manager,
                   struct wl_shm *shm, AppState *state);
void previews_capture_windows(const AppState *state);
void previews_clear(void);
void previews_cleanup(void);
cairo_surface_t *previews_get_surface(const char *address, bool *y_invert);
bool previews_available(void);

#endif
