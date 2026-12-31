/* Has Mesa compile one of the shaders here for Bay Trail, on any PC with Linux: it draws a rectangle
   with it, for a card that is not there. Build Mesa with
       meson setup build -Dgallium-drivers=crocus -Dvulkan-drivers= -Dplatforms= -Dglx=disabled -Dllvm=disabled -Dtools=drm-shim,intel
   and this with -lEGL -lgbm -lGLESv2 from there. Then, with that build's libraries and drivers in
   LD_LIBRARY_PATH, LIBGL_DRIVERS_PATH and GBM_BACKENDS_PATH:
       LD_PRELOAD=.../libintel_noop_drm_shim.so INTEL_STUB_GPU_PLATFORM=byt MESA_SHADER_CACHE_DISABLE=true \
       INTEL_DEBUG=fs,hex,nocompact ./compile glass.frag > glass.txt 2>&1
   (INTEL_DEBUG=bat shows the commands as well.) intel_shaders.py makes the kernel's header of the four texts. */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>

static GLuint compile(GLenum kind, const char *text) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &text, NULL);
    glCompileShader(s);
    return s;
}

int main(int argc, char **argv) {
    static char text[20000];
    FILE *f = argc == 2 ? fopen(argv[1], "r") : NULL;
    if (f == NULL || fread(text, 1, sizeof(text) - 1, f) == 0) return 2;
    struct gbm_device *card = gbm_create_device(open("/dev/dri/renderD128", O_RDWR));
    EGLDisplay display = eglGetPlatformDisplay(0x31D7 /* EGL_PLATFORM_GBM_KHR */, card, NULL);
    if (!eglInitialize(display, NULL, NULL)) return 1;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint version[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    eglMakeCurrent(display, NULL, NULL, eglCreateContext(display, NULL, NULL, version));
    GLuint textures[2], target, buffer, program = glCreateProgram();
    glGenTextures(2, textures);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, textures[i]);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1366, 768);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    }
    glGenFramebuffers(1, &target);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    glViewport(0, 0, 1366, 768);
    glAttachShader(program, compile(GL_VERTEX_SHADER, "#version 300 es\nlayout(location = 0) in vec4 at; out highp vec2 p;\n"
                                                      "void main() { gl_Position = vec4(at.xy, 0.0, 1.0); p = at.zw; }\n"));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, text));
    glLinkProgram(program);
    glUseProgram(program);
    static const float corners[16] = { -1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1 };
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, NULL);
    glEnableVertexAttribArray(0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFinish();
    return glGetError() != 0;
}
