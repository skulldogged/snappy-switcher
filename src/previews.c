#define _GNU_SOURCE

#include "previews.h"
#include "hyprland-toplevel-export-v1-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "[Previews] " fmt "\n", ##__VA_ARGS__)

typedef struct {
  char *address;
  struct hyprland_toplevel_export_frame_v1 *frame;
  struct wl_buffer *buffer;
  void *data;
  size_t size;
  uint32_t format;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  bool y_invert;
  bool copied;
  cairo_surface_t *surface;
} Preview;

static struct hyprland_toplevel_export_manager_v1 *preview_manager = NULL;
static struct wl_shm *preview_shm = NULL;
static AppState *preview_state = NULL;
static Preview *previews = NULL;
static int preview_count = 0;

static void release_capture_objects(Preview *preview) {
  if (preview->frame) {
    hyprland_toplevel_export_frame_v1_destroy(preview->frame);
    preview->frame = NULL;
  }
  if (preview->buffer) {
    wl_buffer_destroy(preview->buffer);
    preview->buffer = NULL;
  }
}

static void preview_reset(Preview *preview) {
  release_capture_objects(preview);
  if (preview->surface) {
    cairo_surface_destroy(preview->surface);
    preview->surface = NULL;
  }
  if (preview->data) {
    munmap(preview->data, preview->size);
    preview->data = NULL;
  }
  free(preview->address);
  memset(preview, 0, sizeof(*preview));
}

static int create_shm_file(size_t size) {
  int fd = memfd_create("snappy-preview", MFD_CLOEXEC);
  if (fd < 0) {
    char name[] = "/tmp/snappy-preview-XXXXXX";
    fd = mkstemp(name);
    if (fd >= 0)
      unlink(name);
  }
  if (fd < 0)
    return -1;
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void frame_buffer(void *data,
                         struct hyprland_toplevel_export_frame_v1 *frame,
                         uint32_t format, uint32_t width, uint32_t height,
                         uint32_t stride) {
  (void)frame;
  Preview *preview = data;
  preview->format = format;
  preview->width = width;
  preview->height = height;
  preview->stride = stride;
}

static void frame_damage(void *data,
                         struct hyprland_toplevel_export_frame_v1 *frame,
                         uint32_t x, uint32_t y, uint32_t width,
                         uint32_t height) {
  (void)data;
  (void)frame;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static void frame_flags(void *data,
                        struct hyprland_toplevel_export_frame_v1 *frame,
                        uint32_t flags) {
  (void)frame;
  Preview *preview = data;
  preview->y_invert =
      (flags & HYPRLAND_TOPLEVEL_EXPORT_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

static void frame_ready(void *data,
                        struct hyprland_toplevel_export_frame_v1 *frame,
                        uint32_t tv_sec_hi, uint32_t tv_sec_lo,
                        uint32_t tv_nsec) {
  (void)frame;
  (void)tv_sec_hi;
  (void)tv_sec_lo;
  (void)tv_nsec;
  Preview *preview = data;

  cairo_format_t cairo_format = preview->format == WL_SHM_FORMAT_ARGB8888
                                    ? CAIRO_FORMAT_ARGB32
                                    : CAIRO_FORMAT_RGB24;
  cairo_surface_t *source = cairo_image_surface_create_for_data(
      preview->data, cairo_format, (int)preview->width, (int)preview->height,
      (int)preview->stride);
  if (cairo_surface_status(source) != CAIRO_STATUS_SUCCESS) {
    LOG("Could not create Cairo surface for %s", preview->address);
    cairo_surface_destroy(source);
  } else {
    /* Keep a bounded thumbnail rather than retaining every full-resolution
     * capture for the lifetime of the overlay. */
    const double max_width = 640.0;
    const double max_height = 400.0;
    double scale_x = max_width / preview->width;
    double scale_y = max_height / preview->height;
    double scale = scale_x < scale_y ? scale_x : scale_y;
    if (scale > 1.0)
      scale = 1.0;
    int thumb_width = (int)(preview->width * scale + 0.5);
    int thumb_height = (int)(preview->height * scale + 0.5);
    if (thumb_width < 1)
      thumb_width = 1;
    if (thumb_height < 1)
      thumb_height = 1;

    preview->surface = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, thumb_width, thumb_height);
    cairo_t *cr = cairo_create(preview->surface);
    if (preview->y_invert) {
      cairo_translate(cr, 0, thumb_height);
      cairo_scale(cr, scale, -scale);
    } else {
      cairo_scale(cr, scale, scale);
    }
    cairo_set_source_surface(cr, source, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(source);
    preview->y_invert = false;

    if (cairo_surface_status(preview->surface) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(preview->surface);
      preview->surface = NULL;
    } else {
      LOG("Captured %s (%ux%u -> %dx%d)", preview->address, preview->width,
          preview->height, thumb_width, thumb_height);
      if (preview_state)
        preview_state->needs_render = true;
    }
  }

  release_capture_objects(preview);
  if (preview->data) {
    munmap(preview->data, preview->size);
    preview->data = NULL;
  }
}

static void frame_failed(void *data,
                         struct hyprland_toplevel_export_frame_v1 *frame) {
  (void)frame;
  Preview *preview = data;
  LOG("Capture failed for %s; keeping icon fallback", preview->address);
  release_capture_objects(preview);
}

static void frame_linux_dmabuf(
    void *data, struct hyprland_toplevel_export_frame_v1 *frame,
    uint32_t format, uint32_t width, uint32_t height) {
  (void)data;
  (void)frame;
  (void)format;
  (void)width;
  (void)height;
}

static void frame_buffer_done(
    void *data, struct hyprland_toplevel_export_frame_v1 *frame) {
  Preview *preview = data;
  if (preview->copied || preview->width == 0 || preview->height == 0 ||
      preview->stride == 0)
    return;

  if (preview->format != WL_SHM_FORMAT_ARGB8888 &&
      preview->format != WL_SHM_FORMAT_XRGB8888) {
    LOG("Unsupported SHM format %u for %s", preview->format,
        preview->address);
    release_capture_objects(preview);
    return;
  }

  preview->size = (size_t)preview->stride * preview->height;
  int fd = create_shm_file(preview->size);
  if (fd < 0) {
    LOG("Could not allocate SHM file for %s: %s", preview->address,
        strerror(errno));
    release_capture_objects(preview);
    return;
  }

  preview->data = mmap(NULL, preview->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, 0);
  if (preview->data == MAP_FAILED) {
    preview->data = NULL;
    close(fd);
    release_capture_objects(preview);
    return;
  }

  struct wl_shm_pool *pool =
      wl_shm_create_pool(preview_shm, fd, (int)preview->size);
  preview->buffer = wl_shm_pool_create_buffer(
      pool, 0, (int)preview->width, (int)preview->height,
      (int)preview->stride, preview->format);
  wl_shm_pool_destroy(pool);
  close(fd);

  if (!preview->buffer) {
    release_capture_objects(preview);
    return;
  }

  preview->copied = true;
  hyprland_toplevel_export_frame_v1_copy(frame, preview->buffer, 1);
}

static const struct hyprland_toplevel_export_frame_v1_listener frame_listener = {
    .buffer = frame_buffer,
    .damage = frame_damage,
    .flags = frame_flags,
    .ready = frame_ready,
    .failed = frame_failed,
    .linux_dmabuf = frame_linux_dmabuf,
    .buffer_done = frame_buffer_done,
};

void previews_init(struct hyprland_toplevel_export_manager_v1 *manager,
                   struct wl_shm *shm, AppState *state) {
  preview_manager = manager;
  preview_shm = shm;
  preview_state = state;
}

bool previews_available(void) {
  return preview_manager != NULL && preview_shm != NULL;
}

void previews_clear(void) {
  for (int i = 0; i < preview_count; i++)
    preview_reset(&previews[i]);
  free(previews);
  previews = NULL;
  preview_count = 0;
}

void previews_capture_windows(const AppState *state) {
  previews_clear();
  if (!previews_available() || !state || state->count <= 0)
    return;

  previews = calloc((size_t)state->count, sizeof(*previews));
  if (!previews)
    return;
  preview_count = state->count;

  for (int i = 0; i < preview_count; i++) {
    Preview *preview = &previews[i];
    const char *address = state->windows[i].address;
    if (!address)
      continue;

    preview->address = strdup(address);
    char *end = NULL;
    unsigned long long raw = strtoull(address, &end, 0);
    if (end == address || *end != '\0') {
      LOG("Invalid Hyprland address %s", address);
      continue;
    }

    preview->frame = hyprland_toplevel_export_manager_v1_capture_toplevel(
        preview_manager, 0, (uint32_t)raw);
    if (preview->frame)
      hyprland_toplevel_export_frame_v1_add_listener(
          preview->frame, &frame_listener, preview);
  }
}

cairo_surface_t *previews_get_surface(const char *address, bool *y_invert) {
  if (y_invert)
    *y_invert = false;
  if (!address)
    return NULL;

  for (int i = 0; i < preview_count; i++) {
    if (previews[i].address && strcmp(previews[i].address, address) == 0 &&
        previews[i].surface) {
      if (y_invert)
        *y_invert = previews[i].y_invert;
      return previews[i].surface;
    }
  }
  return NULL;
}

void previews_cleanup(void) {
  previews_clear();
  preview_manager = NULL;
  preview_shm = NULL;
  preview_state = NULL;
}
