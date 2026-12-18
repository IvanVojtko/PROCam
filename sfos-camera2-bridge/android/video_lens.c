/**
 * @file video_lens.c
 * @brief See video_lens.h.
 */

#include "video_lens.h"

#include "../../src/lensdist.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Newer than the bridge's API level (24): looked up when needed. */
struct AHardwareBuffer;
typedef media_status_t (*reader_new_with_usage_fn)(int32_t width, int32_t height, int32_t format,
                                                   uint64_t usage, int32_t max_images,
                                                   AImageReader **reader);
typedef media_status_t (*image_hardware_buffer_fn)(const AImage *image, struct AHardwareBuffer **buffer);
typedef EGLClientBuffer (*native_client_buffer_fn)(const struct AHardwareBuffer *buffer);
typedef EGLImageKHR (*create_image_fn)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*destroy_image_fn)(EGLDisplay, EGLImageKHR);
typedef EGLBoolean (*presentation_time_fn)(EGLDisplay, EGLSurface, EGLnsecsANDROID);
typedef void (*image_target_texture_fn)(GLenum, GLeglImageOES);

/* GPU-sampled, and for an encoder: the camera then processes the stream
 * as video, as for the encoder's own surface (measured on the JP2, Dec
 * 2026: without it the frames come with the viewfinder's processing, a
 * third of the detail). */
#define LENS_USAGE_GPU_SAMPLED_IMAGE (1ULL << 8)
#define LENS_USAGE_VIDEO_ENCODE (1ULL << 16)
#define LENS_NATIVE_BUFFER_ANDROID 0x3140
#define LENS_RECORDABLE_ANDROID 0x3142
#define LENS_MAX_IMAGES 4
#define LENS_GRID_X 32
#define LENS_GRID_Y 24

struct video_lens {
    int width, height;
    ld_model_t model;
    ANativeWindow *output;
    AImageReader *reader;
    ANativeWindow *input;
    image_hardware_buffer_fn hardware_buffer;

    pthread_t thread;
    bool thread_started;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int pending;            /* images announced and not yet taken */
    bool stop;
    int init_state;         /* 0 starting, 1 ready, -1 failed */
    const char *init_stage;

    atomic_int zoom_milli;
    atomic_long drawn, failed;

    /* The render thread's own. */
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    GLuint program, texture, vbo, ibo;
    GLint attr_pos, attr_tc;
    int mesh_zoom_milli;
    native_client_buffer_fn client_buffer;
    create_image_fn create_image;
    destroy_image_fn destroy_image;
    presentation_time_fn presentation_time;
    image_target_texture_fn image_target_texture;
};

static void *media_symbol(const char *name)
{
    static void *media;
    if (!media) media = dlopen("libmediandk.so", RTLD_NOW);
    return media ? dlsym(media, name) : NULL;
}

static void lens_image_available(void *opaque, AImageReader *reader)
{
    struct video_lens *lens = opaque;
    (void)reader;
    pthread_mutex_lock(&lens->lock);
    lens->pending++;
    pthread_cond_signal(&lens->cond);
    pthread_mutex_unlock(&lens->lock);
}

static GLuint lens_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[256] = "";
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "video-lens shader: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

/* The grid for the current zoom: positions over the whole output (clip
 * space, its first row at the top) and, as texture points, where the lens
 * drew each point of the corrected frame (the frame's first row at t = 0). */
static bool lens_build_mesh(struct video_lens *lens, int zoom_milli)
{
    const double zoom = zoom_milli > 1000 ? zoom_milli / 1000.0 : 1.0;
    const vf_rect_t active = { 0, 0, lens->model.aw, lens->model.ah };
    const vf_rect_t band = vf_field(active, lens->width, lens->height);
    const double field[4] = { band.x + band.w * (1 - 1 / zoom) / 2, band.y + band.h * (1 - 1 / zoom) / 2,
                              band.w / zoom, band.h / zoom };
    ld_view_t view;
    GLfloat vertices[(LENS_GRID_X + 1) * (LENS_GRID_Y + 1) * 4];
    int i, j;
    if (ld_view_init(&view, &lens->model, lens->width, lens->height, field) != 0) return false;
    for (j = 0; j <= LENS_GRID_Y; ++j)
        for (i = 0; i <= LENS_GRID_X; ++i) {
            const double u = (double)i / LENS_GRID_X, v = (double)j / LENS_GRID_Y;
            double su, sv, s, t;
            GLfloat *out = vertices + 4 * (j * (LENS_GRID_X + 1) + i);
            ld_src(&view, u * lens->width - 0.5, v * lens->height - 0.5, &su, &sv);
            s = (su + 0.5) / lens->width;
            t = (sv + 0.5) / lens->height;
            out[0] = (GLfloat)(2 * u - 1);
            out[1] = (GLfloat)(1 - 2 * v);
            out[2] = (GLfloat)(s < 0 ? 0 : s > 1 ? 1 : s);
            out[3] = (GLfloat)(t < 0 ? 0 : t > 1 ? 1 : t);
        }
    glBindBuffer(GL_ARRAY_BUFFER, lens->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    lens->mesh_zoom_milli = zoom_milli;
    return true;
}

static const char *lens_init_gl(struct video_lens *lens)
{
    static const char *vertex =
        "attribute vec2 pos;\n"
        "attribute vec2 tc;\n"
        "varying vec2 v;\n"
        "void main() { v = tc; gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char *fragment =
        "#extension GL_OES_EGL_image_external : require\n"
        /* highp: the frame's pixel positions (up to 3840) and the kernel's
         * fractions need more than mediump's 11 bits (Mali: 16-bit floats). */
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "uniform samplerExternalOES frame;\n"
        "uniform float expand;\n"
        "uniform vec2 size;\n"
        "varying vec2 v;\n"
        /* Catmull-Rom (as the photos' remap): plain bilinear softened the
         * frames by a third (JP2, Dec 2026). Nine bilinear fetches whose
         * positions and weights make up the 4 x 4 kernel. */
        "vec3 catmullRom(vec2 uv) {\n"
        "    vec2 p = uv * size;\n"
        "    vec2 t1 = floor(p - 0.5) + 0.5;\n"
        "    vec2 f = p - t1;\n"
        "    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
        "    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
        "    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
        "    vec2 w3 = f * f * (-0.5 + 0.5 * f);\n"
        "    vec2 w12 = w1 + w2;\n"
        "    vec2 a = (t1 - 1.0) / size, b = (t1 + w2 / w12) / size, c = (t1 + 2.0) / size;\n"
        "    return (texture2D(frame, vec2(a.x, a.y)).rgb * w0.x + texture2D(frame, vec2(b.x, a.y)).rgb * w12.x\n"
        "            + texture2D(frame, vec2(c.x, a.y)).rgb * w3.x) * w0.y\n"
        "         + (texture2D(frame, vec2(a.x, b.y)).rgb * w0.x + texture2D(frame, vec2(b.x, b.y)).rgb * w12.x\n"
        "            + texture2D(frame, vec2(c.x, b.y)).rgb * w3.x) * w12.y\n"
        "         + (texture2D(frame, vec2(a.x, c.y)).rgb * w0.x + texture2D(frame, vec2(b.x, c.y)).rgb * w12.x\n"
        "            + texture2D(frame, vec2(c.x, c.y)).rgb * w3.x) * w3.y;\n"
        "}\n"
        "void main() {\n"
        "    vec3 c = catmullRom(v);\n"
        "    c = mix(c, (c - 16.0 / 255.0) * (255.0 / 219.0), expand);\n"
        "    gl_FragColor = vec4(clamp(c, 0.0, 1.0), 1.0);\n"
        "}\n";
    const EGLint config_attributes[] = {
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        LENS_RECORDABLE_ANDROID, 1,
        EGL_NONE,
    };
    const EGLint context_attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLConfig config;
    EGLint count = 0;
    GLuint vs, fs;
    GLint linked = 0;
    GLushort indices[LENS_GRID_X * LENS_GRID_Y * 6], *index = indices;
    int i, j;

    lens->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (lens->display == EGL_NO_DISPLAY || !eglInitialize(lens->display, NULL, NULL)) return "egl_display";
    lens->client_buffer = (native_client_buffer_fn)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    lens->create_image = (create_image_fn)eglGetProcAddress("eglCreateImageKHR");
    lens->destroy_image = (destroy_image_fn)eglGetProcAddress("eglDestroyImageKHR");
    lens->presentation_time = (presentation_time_fn)eglGetProcAddress("eglPresentationTimeANDROID");
    lens->image_target_texture = (image_target_texture_fn)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!lens->client_buffer || !lens->create_image || !lens->destroy_image ||
            !lens->presentation_time || !lens->image_target_texture)
        return "egl_extensions";
    if (!eglChooseConfig(lens->display, config_attributes, &config, 1, &count) || count < 1)
        return "egl_config";
    lens->context = eglCreateContext(lens->display, config, EGL_NO_CONTEXT, context_attributes);
    if (lens->context == EGL_NO_CONTEXT) return "egl_context";
    lens->surface = eglCreateWindowSurface(lens->display, config, lens->output, NULL);
    if (lens->surface == EGL_NO_SURFACE) return "egl_surface";
    if (!eglMakeCurrent(lens->display, lens->surface, lens->surface, lens->context)) return "egl_current";

    vs = lens_shader(GL_VERTEX_SHADER, vertex);
    fs = lens_shader(GL_FRAGMENT_SHADER, fragment);
    if (!vs || !fs) return "gl_shader";
    lens->program = glCreateProgram();
    glAttachShader(lens->program, vs);
    glAttachShader(lens->program, fs);
    glLinkProgram(lens->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(lens->program, GL_LINK_STATUS, &linked);
    if (!linked) return "gl_program";
    glUseProgram(lens->program);
    lens->attr_pos = glGetAttribLocation(lens->program, "pos");
    lens->attr_tc = glGetAttribLocation(lens->program, "tc");
    glUniform1i(glGetUniformLocation(lens->program, "frame"), 0);
    /* The video buffers are limited-range YUV (16-235), which the sampler
     * turns into RGB as if full range: blacks at 16, whites at 235, the
     * contrast a seventh lower (JP2, Dec 2026). Expanded back here, unless
     * SFOS_LENS_RANGE=full says the sampler already does it. */
    glUniform2f(glGetUniformLocation(lens->program, "size"), (GLfloat)lens->width, (GLfloat)lens->height);
    glUniform1f(glGetUniformLocation(lens->program, "expand"),
                getenv("SFOS_LENS_RANGE") && !strcmp(getenv("SFOS_LENS_RANGE"), "full") ? 0.0f : 1.0f);

    glGenTextures(1, &lens->texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, lens->texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenBuffers(1, &lens->vbo);
    glGenBuffers(1, &lens->ibo);
    for (j = 0; j < LENS_GRID_Y; ++j)
        for (i = 0; i < LENS_GRID_X; ++i) {
            const GLushort a = (GLushort)(j * (LENS_GRID_X + 1) + i), b = (GLushort)(a + 1),
                    c = (GLushort)(a + LENS_GRID_X + 1), d = (GLushort)(c + 1);
            *index++ = a; *index++ = b; *index++ = c;
            *index++ = b; *index++ = d; *index++ = c;
        }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, lens->ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    if (!lens_build_mesh(lens, atomic_load(&lens->zoom_milli))) return "lens_model";
    glViewport(0, 0, lens->width, lens->height);
    return glGetError() == GL_NO_ERROR ? NULL : "gl_setup";
}

static bool lens_draw(struct video_lens *lens, AImage *image)
{
    struct AHardwareBuffer *buffer = NULL;
    int64_t timestamp = 0;
    EGLClientBuffer client;
    EGLImageKHR egl_image;
    const EGLint image_attributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    const int zoom_milli = atomic_load(&lens->zoom_milli);
    if (lens->hardware_buffer(image, &buffer) != AMEDIA_OK || !buffer) return false;
    if (AImage_getTimestamp(image, &timestamp) != AMEDIA_OK) return false;
    client = lens->client_buffer(buffer);
    if (!client) return false;
    egl_image = lens->create_image(lens->display, EGL_NO_CONTEXT, LENS_NATIVE_BUFFER_ANDROID, client,
                                   image_attributes);
    if (egl_image == EGL_NO_IMAGE_KHR) return false;
    if (zoom_milli != lens->mesh_zoom_milli) lens_build_mesh(lens, zoom_milli);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, lens->texture);
    lens->image_target_texture(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)egl_image);
    glBindBuffer(GL_ARRAY_BUFFER, lens->vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, lens->ibo);
    glEnableVertexAttribArray((GLuint)lens->attr_pos);
    glEnableVertexAttribArray((GLuint)lens->attr_tc);
    glVertexAttribPointer((GLuint)lens->attr_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)0);
    glVertexAttribPointer((GLuint)lens->attr_tc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          (const void *)(2 * sizeof(GLfloat)));
    glDrawElements(GL_TRIANGLES, LENS_GRID_X * LENS_GRID_Y * 6, GL_UNSIGNED_SHORT, (const void *)0);
    /* The encoder takes the frame's time from the buffer: the camera's. */
    lens->presentation_time(lens->display, lens->surface, (EGLnsecsANDROID)timestamp);
    eglSwapBuffers(lens->display, lens->surface);
    /* The camera may write into its buffer again only once it is read. */
    glFinish();
    lens->destroy_image(lens->display, egl_image);
    return true;
}

static void *lens_thread(void *opaque)
{
    struct video_lens *lens = opaque;
    const char *stage = lens_init_gl(lens);
    pthread_mutex_lock(&lens->lock);
    lens->init_state = stage ? -1 : 1;
    lens->init_stage = stage;
    pthread_cond_broadcast(&lens->cond);
    pthread_mutex_unlock(&lens->lock);
    while (!stage) {
        AImage *image = NULL;
        pthread_mutex_lock(&lens->lock);
        while (!lens->stop && lens->pending == 0) pthread_cond_wait(&lens->cond, &lens->lock);
        if (lens->stop) {
            pthread_mutex_unlock(&lens->lock);
            break;
        }
        lens->pending = 0;
        pthread_mutex_unlock(&lens->lock);
        /* Every frame in turn (a recording keeps them all). */
        while (AImageReader_acquireNextImage(lens->reader, &image) == AMEDIA_OK && image) {
            if (lens_draw(lens, image)) atomic_fetch_add(&lens->drawn, 1);
            else atomic_fetch_add(&lens->failed, 1);
            AImage_delete(image);
            image = NULL;
        }
    }
    if (lens->display != EGL_NO_DISPLAY) {
        eglMakeCurrent(lens->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (lens->surface != EGL_NO_SURFACE) eglDestroySurface(lens->display, lens->surface);
        if (lens->context != EGL_NO_CONTEXT) eglDestroyContext(lens->display, lens->context);
        /* The helper's only EGL user: a display left initialised is torn
         * down by the driver's unload callback at exit, which crashed the
         * helper (SIGSEGV) after some recordings. A later stage of the
         * same session initialises it again. */
        eglTerminate(lens->display);
        eglReleaseThread();
    }
    return NULL;
}

struct video_lens *video_lens_create(ANativeWindow *output, int width, int height,
                                     const double params[VIDEO_LENS_PARAMS],
                                     int active_w, int active_h, const char **stage)
{
    reader_new_with_usage_fn new_with_usage =
        (reader_new_with_usage_fn)media_symbol("AImageReader_newWithUsage");
    image_hardware_buffer_fn hardware_buffer =
        (image_hardware_buffer_fn)media_symbol("AImage_getHardwareBuffer");
    struct video_lens *lens;
    AImageReader_ImageListener listener;
    int k;
    *stage = "lens_api";
    if (!output || width < 16 || height < 16 || !params || !new_with_usage || !hardware_buffer) return NULL;
    lens = calloc(1, sizeof(*lens));
    if (!lens) return NULL;
    lens->width = width;
    lens->height = height;
    lens->output = output;
    lens->hardware_buffer = hardware_buffer;
    lens->display = EGL_NO_DISPLAY;
    lens->context = EGL_NO_CONTEXT;
    lens->surface = EGL_NO_SURFACE;
    atomic_store(&lens->zoom_milli, 1000);
    /* The profile, bound to the active array (ld_parse's checks, by hand). */
    lens->model.ref_w = (int)params[0];
    lens->model.ref_h = (int)params[1];
    lens->model.ref_fx = params[2];
    lens->model.ref_fy = params[3];
    lens->model.ref_cx = params[4];
    lens->model.ref_cy = params[5];
    for (k = 0; k < 8; ++k) lens->model.k[k] = params[6 + k];
    *stage = "lens_model";
    if (lens->model.ref_w < 16 || lens->model.ref_h < 16 || !(lens->model.ref_fx > 0) ||
            !(lens->model.ref_fy > 0)) {
        free(lens);
        return NULL;
    }
    lens->model.r_fold = ld_fold_radius(&lens->model);
    ld_bind(&lens->model, active_w, active_h);
    pthread_mutex_init(&lens->lock, NULL);
    pthread_cond_init(&lens->cond, NULL);

    *stage = "lens_reader";
    if (new_with_usage(width, height, AIMAGE_FORMAT_PRIVATE,
                       LENS_USAGE_GPU_SAMPLED_IMAGE | LENS_USAGE_VIDEO_ENCODE, LENS_MAX_IMAGES,
                       &lens->reader) != AMEDIA_OK || !lens->reader ||
            AImageReader_getWindow(lens->reader, &lens->input) != AMEDIA_OK || !lens->input) {
        video_lens_destroy(lens);
        return NULL;
    }
    listener.context = lens;
    listener.onImageAvailable = lens_image_available;
    AImageReader_setImageListener(lens->reader, &listener);

    *stage = "lens_thread";
    if (pthread_create(&lens->thread, NULL, lens_thread, lens) != 0) {
        video_lens_destroy(lens);
        return NULL;
    }
    lens->thread_started = true;
    pthread_mutex_lock(&lens->lock);
    while (lens->init_state == 0) pthread_cond_wait(&lens->cond, &lens->lock);
    pthread_mutex_unlock(&lens->lock);
    if (lens->init_state < 0) {
        *stage = lens->init_stage;
        video_lens_destroy(lens);
        return NULL;
    }
    *stage = "done";
    return lens;
}

ANativeWindow *video_lens_input(struct video_lens *lens)
{
    return lens ? lens->input : NULL;
}

void video_lens_set_zoom(struct video_lens *lens, float zoom)
{
    if (lens) atomic_store(&lens->zoom_milli, zoom > 1.0f ? (int)(zoom * 1000.0f + 0.5f) : 1000);
}

void video_lens_counts(const struct video_lens *lens, long *drawn, long *failed)
{
    *drawn = lens ? atomic_load(&lens->drawn) : 0;
    *failed = lens ? atomic_load(&lens->failed) : 0;
}

void video_lens_destroy(struct video_lens *lens)
{
    if (!lens) return;
    if (lens->reader) AImageReader_setImageListener(lens->reader, NULL);
    if (lens->thread_started) {
        pthread_mutex_lock(&lens->lock);
        lens->stop = true;
        pthread_cond_broadcast(&lens->cond);
        pthread_mutex_unlock(&lens->lock);
        pthread_join(lens->thread, NULL);
    }
    if (lens->reader) AImageReader_delete(lens->reader);
    pthread_cond_destroy(&lens->cond);
    pthread_mutex_destroy(&lens->lock);
    free(lens);
}
