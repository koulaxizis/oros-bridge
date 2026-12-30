/* A stand-in for libgphoto2.so.6 (ours, MIT) for the camera test: only the
 * functions orOS Bridge calls, with two cameras on USB, three settings and
 * a "photo" whose bytes name the settings it was taken with.
 *   FAKE_GP_CLAIM=1   opening a camera fails as "claimed by another program"
 *   FAKE_GP_SIZE=n    the photo is n bytes (default 3000000, so it comes in
 *                     more than one frame)
 *   FAKE_GP_FILE=path the photo is this file (a real JPEG for a page test) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

typedef struct { char name[128]; char folder[1024]; } CameraFilePath;
typedef struct { int dummy; } GPContext;
typedef struct { int n; char names[8][64]; char values[8][64]; } CameraList;
typedef struct { char port[64]; int inited; } Camera;
typedef struct { unsigned char* data; unsigned long size; } CameraFile;
typedef struct { int n; } GPPortInfoList;

typedef struct W {
  char name[32];
  int type;   /* 0 window, 5 radio, 6 menu */
  char value[64];
  const char* const* choices;
  int nchoices;
  struct W* kids[4];
  int nkids;
} CameraWidget;

static const char* const ISO[] = {"100", "200", "400", "800"};
static const char* const FN[] = {"f/2.8", "f/4", "f/5.6"};
static const char* const SS[] = {"1/60", "1/125", "1/250"};
static char gIso[64] = "100", gFn[64] = "f/4", gSs[64] = "1/125";
static int gShots = 0;

EXPORT GPContext* gp_context_new(void) { return calloc(1, sizeof(GPContext)); }
EXPORT void gp_context_unref(GPContext* c) { free(c); }
EXPORT int gp_list_new(CameraList** l) { *l = calloc(1, sizeof(CameraList)); return 0; }
EXPORT int gp_list_free(CameraList* l) { free(l); return 0; }
EXPORT int gp_list_count(CameraList* l) { return l->n; }
EXPORT int gp_list_get_name(CameraList* l, int i, const char** s) { if (i < 0 || i >= l->n) return -2; *s = l->names[i]; return 0; }
EXPORT int gp_list_get_value(CameraList* l, int i, const char** s) { if (i < 0 || i >= l->n) return -2; *s = l->values[i]; return 0; }
EXPORT int gp_camera_autodetect(CameraList* l, GPContext* c) {
  (void)c;
  strcpy(l->names[0], "Test Camera A"); strcpy(l->values[0], "usb:001,004");
  strcpy(l->names[1], "Test Camera B"); strcpy(l->values[1], "usb:001,005");
  strcpy(l->names[2], "Not a port"); strcpy(l->values[2], "disk:/media/x");
  l->n = 3;
  return 0;
}
EXPORT int gp_camera_new(Camera** c) { *c = calloc(1, sizeof(Camera)); return 0; }
EXPORT int gp_port_info_list_new(GPPortInfoList** l) { *l = calloc(1, sizeof(GPPortInfoList)); return 0; }
EXPORT int gp_port_info_list_load(GPPortInfoList* l) { l->n = 2; return 0; }
EXPORT int gp_port_info_list_free(GPPortInfoList* l) { free(l); return 0; }
EXPORT int gp_port_info_list_lookup_path(GPPortInfoList* l, const char* p) {
  (void)l;
  if (!strcmp(p, "usb:001,004")) return 0;
  if (!strcmp(p, "usb:001,005")) return 1;
  return -2;
}
EXPORT int gp_port_info_list_get_info(GPPortInfoList* l, int i, void** info) {
  (void)l;
  *info = (void*)(i == 0 ? "usb:001,004" : "usb:001,005");
  return 0;
}
EXPORT int gp_camera_set_port_info(Camera* c, void* info) { snprintf(c->port, sizeof c->port, "%s", (const char*)info); return 0; }
EXPORT int gp_camera_init(Camera* c, GPContext* x) {
  (void)x;
  const char* claim = getenv("FAKE_GP_CLAIM");
  if (claim && *claim == '1') return -53;
  c->inited = 1;
  return 0;
}
EXPORT int gp_camera_exit(Camera* c, GPContext* x) { (void)x; c->inited = 0; return 0; }
EXPORT int gp_camera_unref(Camera* c) { free(c); return 0; }

static CameraWidget* leaf(const char* name, int type, const char* value, const char* const* ch, int n) {
  CameraWidget* w = calloc(1, sizeof(CameraWidget));
  snprintf(w->name, sizeof w->name, "%s", name);
  w->type = type;
  snprintf(w->value, sizeof w->value, "%s", value);
  w->choices = ch;
  w->nchoices = n;
  return w;
}
EXPORT int gp_camera_get_config(Camera* c, CameraWidget** out, GPContext* x) {
  (void)c; (void)x;
  CameraWidget* r = leaf("main", 0, "", NULL, 0);
  r->kids[0] = leaf("iso", 5, gIso, ISO, 4);
  r->kids[1] = leaf("f-number", 6, gFn, FN, 3);
  r->kids[2] = leaf("shutterspeed", 5, gSs, SS, 3);
  r->nkids = 3;
  *out = r;
  return 0;
}
EXPORT int gp_camera_set_config(Camera* c, CameraWidget* r, GPContext* x) {
  (void)c; (void)x;
  snprintf(gIso, sizeof gIso, "%s", r->kids[0]->value);
  snprintf(gFn, sizeof gFn, "%s", r->kids[1]->value);
  snprintf(gSs, sizeof gSs, "%s", r->kids[2]->value);
  return 0;
}
EXPORT int gp_widget_get_child_by_name(CameraWidget* w, const char* name, CameraWidget** out) {
  for (int i = 0; i < w->nkids; i++) if (!strcmp(w->kids[i]->name, name)) { *out = w->kids[i]; return 0; }
  return -2;
}
EXPORT int gp_widget_get_type(CameraWidget* w, int* t) { *t = w->type; return 0; }
EXPORT int gp_widget_get_value(CameraWidget* w, void* v) { *(const char**)v = w->value; return 0; }
EXPORT int gp_widget_set_value(CameraWidget* w, const void* v) {
  for (int i = 0; i < w->nchoices; i++) if (!strcmp(w->choices[i], (const char*)v)) { snprintf(w->value, sizeof w->value, "%s", (const char*)v); return 0; }
  return -2;
}
EXPORT int gp_widget_count_choices(CameraWidget* w) { return w->nchoices; }
EXPORT int gp_widget_get_choice(CameraWidget* w, int i, const char** s) { if (i < 0 || i >= w->nchoices) return -2; *s = w->choices[i]; return 0; }
EXPORT int gp_widget_get_readonly(CameraWidget* w, int* ro) { (void)w; *ro = 0; return 0; }
EXPORT int gp_widget_free(CameraWidget* w) {
  for (int i = 0; i < w->nkids; i++) gp_widget_free(w->kids[i]);
  free(w);
  return 0;
}
EXPORT int gp_camera_capture(Camera* c, int type, CameraFilePath* p, GPContext* x) {
  (void)x;
  if (!c->inited || type != 0) return -1;
  gShots++;
  snprintf(p->folder, sizeof p->folder, "/store_00010001/DCIM/100TEST");
  snprintf(p->name, sizeof p->name, "../IMG_%04d.JPG", gShots);   /* a name with a path, the bridge keeps only the base */
  return 0;
}
EXPORT int gp_file_new(CameraFile** f) { *f = calloc(1, sizeof(CameraFile)); return 0; }
EXPORT int gp_file_unref(CameraFile* f) { free(f->data); free(f); return 0; }
EXPORT int gp_camera_file_get(Camera* c, const char* folder, const char* name, int type, CameraFile* f, GPContext* x) {
  (void)c; (void)folder; (void)x;
  if (type != 1) return -1;
  const char* real = getenv("FAKE_GP_FILE");
  if (real && *real) {
    FILE* fp = fopen(real, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len <= 0) { fclose(fp); return -1; }
    f->data = malloc((size_t)len);
    f->size = (unsigned long)fread(f->data, 1, (size_t)len, fp);
    fclose(fp);
    return 0;
  }
  const char* sz = getenv("FAKE_GP_SIZE");
  unsigned long n = sz ? strtoul(sz, NULL, 10) : 3000000ul;
  if (n < 64) n = 64;
  f->data = malloc(n);
  f->size = n;
  for (unsigned long i = 0; i < n; i++) f->data[i] = (unsigned char)(i * 31 + 7);
  int k = snprintf((char*)f->data, 64, "FAKE %s %s %s %s|", name, gIso, gFn, gSs);
  (void)k;
  return 0;
}
EXPORT int gp_file_get_data_and_size(CameraFile* f, const char** d, unsigned long* n) { *d = (const char*)f->data; *n = f->size; return 0; }
EXPORT const char* gp_result_as_string(int r) {
  if (r == -53) return "Could not claim the USB device";
  return "Unspecified error";
}
