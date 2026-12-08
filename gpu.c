#include "gpu.h"
#include "hud.h"
#include "frame.h"
#include <switch.h>
#include <stdatomic.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

static struct {
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    GLuint program;
    GLuint planes[2], hud_texture;
    GLuint vao;
    GLint visible, image_size, clip_rect, hud_pass, dither_amount;
    unsigned width, height, surface_width, surface_height;
} gpu;

static atomic_bool dither_enabled;

void gpu_set_dither(bool enabled)
{
    atomic_store_explicit(&dither_enabled, enabled, memory_order_relaxed);
}

static const char vertex_source[] =
    "#version 300 es\n"
    "uniform highp vec4 clip_rect;\n"
    "out highp vec2 image_uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "  image_uv = vec2(p.x, 1.0 - p.y);\n"
    "  gl_Position = vec4(clip_rect.xy + p * clip_rect.zw, 0.0, 1.0);\n"
    "}\n";

static const char fragment_source[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "in highp vec2 image_uv; out vec4 color;\n"
    "uniform highp sampler2D luma; uniform highp sampler2D chroma;\n"
    "uniform ivec2 visible; uniform ivec2 image_size;\n"
    "uniform highp sampler2D hud_pixels; uniform bool hud_pass; uniform float dither_amount;\n"
    "void main() {\n"
    "  if (hud_pass) { color = vec4(vec3(texture(hud_pixels,image_uv).r),1.0); return; }\n"
    "  ivec2 size = textureSize(luma, 0);\n"
    "  ivec2 pixel = clamp(ivec2(image_uv * vec2(image_size)), ivec2(0), image_size - 1);\n"
    "  ivec2 p = ivec2(pixel.x * size.x / image_size.x,\n"
    "                 visible.x + pixel.y * visible.y / image_size.y);\n"
    "  float y = texelFetch(luma,p,0).r;\n"
    "  vec2 c = texelFetch(chroma,p / 2,0).rg;\n"
    "  float l = 298.0 * (y * 255.0 - 16.0);\n"
    "  c = c * 255.0 - 128.0;\n"
    "  vec3 rgb = (l + vec3(409.0*c.y, -100.0*c.x-208.0*c.y, 516.0*c.x)) / 65280.0;\n"
    "  if (dither_amount > 0.0) {\n"
    "    ivec2 xy = ivec2(gl_FragCoord.xy) & ivec2(3);\n"
    "    const int ranks[16] = int[16](0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5);\n"
    "    rgb += (float(ranks[xy.y * 4 + xy.x]) - 7.5) * dither_amount;\n"
    "  }\n"
    "  color = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char info[512] = {0};
        glGetShaderInfoLog(shader, sizeof(info), NULL, info);
        frame_log("GPU shader compile failed: %s", info);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool gpu_bind(void)
{
    if (eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context))
        return true;
    frame_log("GPU EGL context bind failed: 0x%x", eglGetError());
    return false;
}

void gpu_unbind(void)
{
    eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void gpu_close(void)
{
    if (gpu.display == EGL_NO_DISPLAY)
        return;
    gpu_unbind();
    if (gpu.context != EGL_NO_CONTEXT)
        eglDestroyContext(gpu.display, gpu.context);
    if (gpu.surface != EGL_NO_SURFACE)
        eglDestroySurface(gpu.display, gpu.surface);
    eglTerminate(gpu.display);
    eglReleaseThread();
    memset(&gpu, 0, sizeof(gpu));
}

bool gpu_open(unsigned width, unsigned height)
{
    const EGLint options[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    const EGLint context[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig config;
    EGLint count, surface_width, surface_height;
    NWindow *window = nwindowGetDefault();
    Result dimensions = nwindowSetDimensions(window, width, height);
    if (R_FAILED(dimensions)) {
        frame_log("GPU window dimensions failed: 0x%x", dimensions);
        return false;
    }
    gpu.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (gpu.display == EGL_NO_DISPLAY || !eglInitialize(gpu.display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(gpu.display, options, &config, 1, &count) || count == 0)
        goto failed;
    gpu.surface = eglCreateWindowSurface(gpu.display, config, window, NULL);
    if (gpu.surface == EGL_NO_SURFACE)
        goto failed;
    gpu.context = eglCreateContext(gpu.display, config, EGL_NO_CONTEXT, context);
    if (gpu.context == EGL_NO_CONTEXT || !gpu_bind())
        goto failed;
    if (!eglQuerySurface(gpu.display, gpu.surface, EGL_WIDTH, &surface_width) ||
        !eglQuerySurface(gpu.display, gpu.surface, EGL_HEIGHT, &surface_height))
        goto failed;
    if (surface_width != (EGLint)width || surface_height != (EGLint)height) {
        frame_log("GPU surface size %dx%d differs from requested %ux%u", surface_width,
                  surface_height, width, height);
        goto failed;
    }
    gpu.surface_width = width;
    gpu.surface_height = height;
    if (!eglSwapInterval(gpu.display, 1))
        goto failed;

    GLuint vertex = compile(GL_VERTEX_SHADER, vertex_source);
    GLuint fragment = compile(GL_FRAGMENT_SHADER, fragment_source);
    if (!vertex || !fragment)
        goto failed;
    gpu.program = glCreateProgram();
    glAttachShader(gpu.program, vertex);
    glAttachShader(gpu.program, fragment);
    glLinkProgram(gpu.program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked;
    glGetProgramiv(gpu.program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char info[512] = {0};
        glGetProgramInfoLog(gpu.program, sizeof(info), NULL, info);
        frame_log("GPU shader link failed: %s", info);
        goto failed;
    }
    glUseProgram(gpu.program);
    glUniform1i(glGetUniformLocation(gpu.program, "luma"), 0);
    glUniform1i(glGetUniformLocation(gpu.program, "chroma"), 1);
    glUniform1i(glGetUniformLocation(gpu.program, "hud_pixels"), 2);
    gpu.dither_amount = glGetUniformLocation(gpu.program, "dither_amount");
    gpu.hud_pass = glGetUniformLocation(gpu.program, "hud_pass");
    gpu.visible = glGetUniformLocation(gpu.program, "visible");
    gpu.image_size = glGetUniformLocation(gpu.program, "image_size");
    gpu.clip_rect = glGetUniformLocation(gpu.program, "clip_rect");
    glGenVertexArrays(1, &gpu.vao);
    glBindVertexArray(gpu.vao);
    glGenTextures(2, gpu.planes);
    for (unsigned i = 0; i < 2; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, gpu.planes[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    glGenTextures(1, &gpu.hud_texture);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, gpu.hud_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, HUD_WIDTH, HUD_HEIGHT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glClearColor(0, 0, 0, 1);
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        frame_log("GPU GL setup error: 0x%x", error);
        goto failed;
    }
    const GLubyte *renderer = glGetString(GL_RENDERER);
    frame_log("GPU renderer: %s (%ux%u)", renderer ? (const char *)renderer : "unknown", width, height);
    return true;

failed:
    frame_log("GPU startup failed (EGL 0x%x)", eglGetError());
    gpu_close();
    return false;
}

bool gpu_draw(const uint8_t *nv12, unsigned width, unsigned height, unsigned visible_top,
              unsigned visible_height, unsigned left, unsigned bottom,
              unsigned output_width, unsigned output_height)
{
    bool resize = gpu.width != width || gpu.height != height;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned divisor = i + 1;
        GLenum format = i ? GL_RG : GL_RED;
        const uint8_t *data = nv12 + (i ? (size_t)width * height : 0);
        glActiveTexture(GL_TEXTURE0 + i);
        if (resize)
            glTexImage2D(GL_TEXTURE_2D, 0, i ? GL_RG8 : GL_R8, width / divisor,
                         height / divisor, 0, format, GL_UNSIGNED_BYTE, data);
        else
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width / divisor, height / divisor,
                            format, GL_UNSIGNED_BYTE, data);
    }
    gpu.width = width;
    gpu.height = height;
    glViewport(0, 0, gpu.surface_width, gpu.surface_height);
    bool border = left || bottom || output_width != gpu.surface_width ||
                  output_height != gpu.surface_height;
    if (border) {
        glDisable(GL_SCISSOR_TEST);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(left, bottom, output_width, output_height);
    }
    float x_scale = 2.0f / gpu.surface_width;
    float y_scale = 2.0f / gpu.surface_height;
    glUniform4f(gpu.clip_rect, left * x_scale - 1.0f, bottom * y_scale - 1.0f,
                output_width * x_scale, output_height * y_scale);
    glUniform2i(gpu.image_size, output_width, output_height);
    glUniform2i(gpu.visible, visible_top, visible_height);
    glUniform1f(gpu.dither_amount,
                atomic_load_explicit(&dither_enabled, memory_order_relaxed) ? 1.0f / 4080.0f : 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (border)
        glDisable(GL_SCISSOR_TEST);
    uint8_t overlay[HUD_WIDTH * HUD_HEIGHT];
    if (hud_snapshot(overlay)) {
        glActiveTexture(GL_TEXTURE2);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, HUD_WIDTH, HUD_HEIGHT, GL_RED, GL_UNSIGNED_BYTE, overlay);
        glUniform1i(gpu.hud_pass, 1);
        glUniform4f(gpu.clip_rect, HUD_MARGIN * x_scale - 1.0f,
                    1.0f - (HUD_MARGIN + HUD_HEIGHT * HUD_SCALE) * y_scale,
                    HUD_WIDTH * HUD_SCALE * x_scale, HUD_HEIGHT * HUD_SCALE * y_scale);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glUniform1i(gpu.hud_pass, 0);
    }
    GLenum error = glGetError();
    if (error != GL_NO_ERROR)
        frame_log("GPU GL draw error: 0x%x", error);
    return error == GL_NO_ERROR;
}

bool gpu_present(void)
{
    if (eglSwapBuffers(gpu.display, gpu.surface))
        return true;
    frame_log("GPU EGL present error: 0x%x", eglGetError());
    return false;
}
