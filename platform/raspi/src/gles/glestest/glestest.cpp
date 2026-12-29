//
// CEonPi BSP: OpenGL ES 2.0 test through libEGL.dll / libGLESv2.dll
// (glestest.exe).
//
//   glestest [-n loops] [-hold]
//   glestest -window [-seconds n] [-stage n] [-fps n]
//   glestest -overlay [cx cy] [-seconds n] [-stage n] [-fps n]
//
// Draws off-screen, reads the pixels back and compares them:
//
//   triangle    one colour, exact coverage on both sides of the edges
//   gradient    a colour per corner, interpolated
//   blend       half transparent over opaque
//   texture     sizes above and below the bulk transfer limit, odd sizes and
//               row alignments, whole and partial updates: every byte
//   buffers     vertex and index buffers, a matrix uniform
//   errors      a broken program gives a message; glGetError reports misuse
//   threads     two threads with a context each, at the same time
//
// -n repeats everything, each time with new contexts and surfaces. -hold
// fills some GPU memory and waits to be killed (test of the cleanup).
// Exit code 0 = all passed.
//
// -window draws in a window and takes it through the stages in WindowTest (or
// only one of them, from 1), n seconds each. -fps limits the frame rate.
// -overlay does the same with a transparent surface of a fixed size (640x480),
// which the display scales to the window (EglSetWindowOptions).
// Only the HDMI output shows the result: the pixels are on a display plane,
// not in the desktop's memory.
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <eglwindow.h>

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[512];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 511, pszFormat, args);
    va_end(args);
    sz[511] = 0;
    wprintf(L"%s", sz);
    fflush(stdout);
    RETAILMSG(1, (L"glestest: %s", sz));
}

//------------------------------------------------------------------------------
// Context and off-screen surface
//

typedef struct {
    EGLDisplay dpy;
    EGLSurface surf;
    EGLContext ctx;
    int cx, cy;
} TARGET;

static BOOL TargetCreate(TARGET *t, int cx, int cy)
{
    static const EGLint s_config[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 16, EGL_NONE };
    static const EGLint s_context[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLint surface[] = { EGL_WIDTH, cx, EGL_HEIGHT, cy, EGL_NONE };
    EGLConfig config;
    EGLint n = 0;

    memset(t, 0, sizeof(*t));
    t->cx = cx;
    t->cy = cy;
    t->dpy = eglGetDisplay((EGLNativeDisplayType)EGL_DEFAULT_DISPLAY);
    if (t->dpy == EGL_NO_DISPLAY) {
        Log(L"eglGetDisplay: no OpenGL ES (see the debug output)\r\n");
        return FALSE;
    }
    if (!eglInitialize(t->dpy, NULL, NULL) ||
        !eglChooseConfig(t->dpy, s_config, &config, 1, &n) || n == 0 ||
        (t->surf = eglCreatePbufferSurface(t->dpy, config, surface)) == EGL_NO_SURFACE ||
        (t->ctx = eglCreateContext(t->dpy, config, EGL_NO_CONTEXT, s_context)) == EGL_NO_CONTEXT ||
        !eglMakeCurrent(t->dpy, t->surf, t->surf, t->ctx)) {
        Log(L"EGL set-up of %dx%d failed: error %x, %d configs\r\n", cx, cy, eglGetError(), n);
        return FALSE;
    }
    glViewport(0, 0, cx, cy);
    return TRUE;
}

static void TargetDestroy(TARGET *t)
{
    if (t->dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(t->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (t->ctx != EGL_NO_CONTEXT) eglDestroyContext(t->dpy, t->ctx);
    if (t->surf != EGL_NO_SURFACE) eglDestroySurface(t->dpy, t->surf);
}

//------------------------------------------------------------------------------
// Helpers
//

static GLuint Shader(GLenum type, const char *psz, char *pszLog, int cchLog)
{
    GLuint sh = glCreateShader(type);
    GLint fOk = 0;

    glShaderSource(sh, 1, &psz, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &fOk);
    if (fOk) return sh;
    pszLog[0] = 0;
    glGetShaderInfoLog(sh, cchLog, NULL, pszLog);
    glDeleteShader(sh);
    return 0;
}

// Attributes: 0 = "pos", 1 = "attr"
static GLuint Program(const char *pszVertex, const char *pszFragment)
{
    char szLog[256];
    GLuint vs, fs, prog;
    GLint fOk = 0;

    vs = Shader(GL_VERTEX_SHADER, pszVertex, szLog, sizeof(szLog));
    fs = vs ? Shader(GL_FRAGMENT_SHADER, pszFragment, szLog, sizeof(szLog)) : 0;
    if (vs == 0 || fs == 0) {
        Log(L"%s shader: %S\r\n", vs ? L"fragment" : L"vertex", szLog);
        return 0;
    }
    prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "pos");
    glBindAttribLocation(prog, 1, "attr");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(prog, GL_LINK_STATUS, &fOk);
    if (!fOk) {
        szLog[0] = 0;
        glGetProgramInfoLog(prog, sizeof(szLog), NULL, szLog);
        Log(L"link: %S\r\n", szLog);
        glDeleteProgram(prog);
        return 0;
    }
    glUseProgram(prog);
    return prog;
}

static const char s_vsPlain[] =
    "attribute vec2 pos;\n"
    "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char s_fsColor[] =
    "precision mediump float;\n"
    "uniform vec4 color;\n"
    "void main() { gl_FragColor = color; }\n";

static BYTE *ReadBack(const TARGET *t)
{
    BYTE *p = (BYTE *)malloc(t->cx * t->cy * 4);

    if (p != NULL) {
        memset(p, 0xCD, t->cx * t->cy * 4);
        glReadPixels(0, 0, t->cx, t->cy, GL_RGBA, GL_UNSIGNED_BYTE, p);
    }
    return p;
}

static BOOL Near(const BYTE *p, int r, int g, int b, int a, int tol)
{
    return abs(p[0] - r) <= tol && abs(p[1] - g) <= tol && abs(p[2] - b) <= tol &&
        abs(p[3] - a) <= tol;
}

static BOOL NoGlError(LPCWSTR pszTest)
{
    GLenum e = glGetError();

    if (e == GL_NO_ERROR) return TRUE;
    Log(L"%s: glGetError %x\r\n", pszTest, e);
    return FALSE;
}

//------------------------------------------------------------------------------
// Tests
//

// Corners in pixels: (16,16) (240,16) (16,240) on 256x256; the slanted edge is
// x + y = 256. y counts from the bottom, as in glReadPixels.
static BOOL TestTriangle(void)
{
    static const GLfloat s_v[] = { -0.875f, -0.875f, 0.875f, -0.875f, -0.875f, 0.875f };
    TARGET t;
    BYTE *p = NULL;
    GLuint prog;
    int x, y, nBad = 0, nIn = 0;
    BOOL fOk = FALSE;

    if (TargetCreate(&t, 256, 256) && (prog = Program(s_vsPlain, s_fsColor)) != 0) {
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUniform4f(glGetUniformLocation(prog, "color"), 1, 0.5f, 0, 1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, s_v);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        p = ReadBack(&t);
        for (y = 0; p != NULL && y < 256; y++) {
            for (x = 0; x < 256; x++) {
                const BYTE *q = p + (y * 256 + x) * 4;
                int d = x + y + 1 - 256;        // pixel centre against the edge
                BOOL fIn = x >= 16 && y >= 16 && d < 0;
                if (d == 0 && x >= 16 && y >= 16) continue;     // on the edge
                if (fIn) nIn++;
                if (!(fIn ? Near(q, 255, 128, 0, 255, 1) : Near(q, 0, 0, 255, 255, 0))) {
                    if (nBad++ == 0) Log(L"triangle: pixel %d,%d is %d,%d,%d,%d\r\n", x, y,
                        q[0], q[1], q[2], q[3]);
                }
            }
        }
        fOk = p != NULL && NoGlError(L"triangle") && nBad == 0;
        Log(L"triangle: %d pixels inside, %d wrong of 65536\r\n", nIn, nBad);
        free(p);
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    return fOk;
}

static BOOL TestGradient(void)
{
    static const GLfloat s_v[] = {          // x, y, r, g, b
        -1, -1, 1, 0, 0,   1, -1, 0, 1, 0,   -1, 1, 0, 0, 1 };
    TARGET t;
    BYTE *p = NULL;
    GLuint prog;
    int x, y, nBad = 0;
    BOOL fOk = FALSE;

    if (TargetCreate(&t, 200, 100) && (prog = Program(
            "attribute vec2 pos; attribute vec3 attr; varying vec3 c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); c = attr; }\n",
            "precision mediump float; varying vec3 c;\n"
            "void main() { gl_FragColor = vec4(c, 1.0); }\n")) != 0) {
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, s_v);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, s_v + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        p = ReadBack(&t);
        for (y = 0; p != NULL && y < 100; y++) {
            for (x = 0; x < 200; x++) {
                const BYTE *q = p + (y * 200 + x) * 4;
                float g = (x + 0.5f) / 200, b = (y + 0.5f) / 100, r = 1 - g - b;
                if (r < 0.01f) continue;
                if (!Near(q, (int)(r * 255 + 0.5f), (int)(g * 255 + 0.5f),
                    (int)(b * 255 + 0.5f), 255, 3)) {
                    if (nBad++ == 0) Log(L"gradient: pixel %d,%d is %d,%d,%d,%d\r\n", x, y,
                        q[0], q[1], q[2], q[3]);
                }
            }
        }
        fOk = p != NULL && NoGlError(L"gradient") && nBad == 0;
        Log(L"gradient: %d wrong\r\n", nBad);
        free(p);
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    return fOk;
}

static BOOL TestBlend(void)
{
    static const GLfloat s_v[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    TARGET t;
    BYTE *p = NULL;
    GLuint prog;
    BOOL fOk = FALSE;

    if (TargetCreate(&t, 32, 32) && (prog = Program(s_vsPlain, s_fsColor)) != 0) {
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUniform4f(glGetUniformLocation(prog, "color"), 1, 0, 0, 0.25f);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, s_v);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        p = ReadBack(&t);
        if (p != NULL) {
            const BYTE *q = p + (16 * 32 + 16) * 4;
            fOk = q[0] >= 62 && q[0] <= 66 && q[1] == 0 && q[2] >= 189 && q[2] <= 193;
            Log(L"blend: %d,%d,%d (expected about 64,0,191)\r\n", q[0], q[1], q[2]);
        }
        fOk = NoGlError(L"blend") && fOk;
        free(p);
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    return fOk;
}

// Uploads a random picture, replaces a part of it, draws it 1:1 and compares
static BOOL TestTexture(int cx, int cy, GLenum format, int nAlign)
{
    static const GLfloat s_v[] = {          // x, y, u, v
        -1, -1, 0, 0,   1, -1, 1, 0,   -1, 1, 0, 1,   1, 1, 1, 1 };
    int nBpp = (format == GL_RGBA) ? 4 : 3;
    int cbRow = (cx * nBpp + nAlign - 1) / nAlign * nAlign;
    int px = cx / 4, py = cy / 4, pcx = cx / 3, pcy = cy / 3;
    int cbPart = (pcx * nBpp + nAlign - 1) / nAlign * nAlign;
    TARGET t;
    BYTE *pTex, *pPart, *p = NULL;
    GLuint prog, tex = 0;
    int x, y, i, nBad = 0;
    DWORD dwSeed = cx * 65537 + cy;
    BOOL fOk = FALSE;

    pTex = (BYTE *)malloc(cbRow * cy);
    pPart = (BYTE *)malloc(cbPart * pcy);
    if (pTex == NULL || pPart == NULL) {
        free(pTex);
        free(pPart);
        return FALSE;
    }
    for (i = 0; i < cbRow * cy; i++) {
        dwSeed = dwSeed * 1664525 + 1013904223;
        pTex[i] = (BYTE)(dwSeed >> 24);
    }
    for (i = 0; i < cbPart * pcy; i++) pPart[i] = (BYTE)(i * 7);

    if (TargetCreate(&t, cx, cy) && (prog = Program(
            "attribute vec2 pos; attribute vec2 attr; varying vec2 uv;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); uv = attr; }\n",
            "precision highp float; varying vec2 uv; uniform sampler2D tex;\n"
            "void main() { gl_FragColor = texture2D(tex, uv); }\n")) != 0) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, nAlign);
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, format, cx, cy, 0, format, GL_UNSIGNED_BYTE, pTex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, px, py, pcx, pcy, format, GL_UNSIGNED_BYTE, pPart);
        glUniform1i(glGetUniformLocation(prog, "tex"), 0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, s_v);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, s_v + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        p = ReadBack(&t);
        for (y = 0; p != NULL && y < cy; y++) {
            for (x = 0; x < cx; x++) {
                const BYTE *q = p + (y * cx + x) * 4, *w = pTex + y * cbRow + x * nBpp;
                if (x >= px && x < px + pcx && y >= py && y < py + pcy)
                    w = pPart + (y - py) * cbPart + (x - px) * nBpp;
                if (!Near(q, w[0], w[1], w[2], (nBpp == 4) ? w[3] : 255, 0)) {
                    if (nBad++ == 0) Log(L"texture: pixel %d,%d is %d,%d,%d,%d, expected "
                        L"%d,%d,%d\r\n", x, y, q[0], q[1], q[2], q[3], w[0], w[1], w[2]);
                }
            }
        }
        fOk = p != NULL && NoGlError(L"texture") && nBad == 0;
        Log(L"texture %dx%d, %d bytes per pixel, rows aligned to %d: %d of %d wrong\r\n", cx,
            cy, nBpp, nAlign, nBad, cx * cy);
        free(p);
        glDeleteTextures(1, &tex);
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    free(pTex);
    free(pPart);
    return fOk;
}

// A grid of 40x40 cells from buffers, large enough for a bulk transfer; the
// matrix shrinks it to the middle quarter
static BOOL TestBuffers(void)
{
    enum { N = 40 };
    static const GLfloat s_m[16] = { 0.5f, 0, 0, 0,  0, 0.5f, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    static GLfloat s_v[(N + 1) * (N + 1)][2];
    static GLushort s_i[N * N * 6];
    TARGET t;
    BYTE *p = NULL;
    GLuint prog, buf[2];
    int x, y, n = 0, nBad = 0;
    BOOL fOk = FALSE;

    for (y = 0; y <= N; y++) {
        for (x = 0; x <= N; x++) {
            s_v[y * (N + 1) + x][0] = 2.0f * x / N - 1;
            s_v[y * (N + 1) + x][1] = 2.0f * y / N - 1;
        }
    }
    for (y = 0; y < N; y++) {
        for (x = 0; x < N; x++) {
            GLushort a = (GLushort)(y * (N + 1) + x), b = a + N + 1;
            s_i[n++] = a; s_i[n++] = a + 1; s_i[n++] = b;
            s_i[n++] = b; s_i[n++] = a + 1; s_i[n++] = b + 1;
        }
    }
    if (TargetCreate(&t, 128, 128) && (prog = Program(
            "attribute vec2 pos; uniform mat4 m;\n"
            "void main() { gl_Position = m * vec4(pos, 0.0, 1.0); }\n", s_fsColor)) != 0) {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenBuffers(2, buf);
        glBindBuffer(GL_ARRAY_BUFFER, buf[0]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(s_v), s_v, GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf[1]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(s_i), s_i, GL_STATIC_DRAW);
        glUniformMatrix4fv(glGetUniformLocation(prog, "m"), 1, GL_FALSE, s_m);
        glUniform4f(glGetUniformLocation(prog, "color"), 0, 1, 0, 1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glEnableVertexAttribArray(0);
        glDrawElements(GL_TRIANGLES, N * N * 6, GL_UNSIGNED_SHORT, 0);
        p = ReadBack(&t);
        for (y = 0; p != NULL && y < 128; y++) {
            for (x = 0; x < 128; x++) {
                BOOL fIn = x >= 32 && x < 96 && y >= 32 && y < 96;
                if (!Near(p + (y * 128 + x) * 4, 0, fIn ? 255 : 0, 0, 255, 0)) nBad++;
            }
        }
        fOk = p != NULL && NoGlError(L"buffers") && nBad == 0;
        Log(L"buffers: %d indices, %d of 16384 pixels wrong\r\n", n, nBad);
        free(p);
        glDeleteBuffers(2, buf);
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    return fOk;
}

// glGetError only asks the firmware when a call may have failed: an error must
// show up at once, exactly once, and also when the call has been sent already
static BOOL TestErrorChecks(void)
{
    int nBad = 0, i;

    while (glGetError() != GL_NO_ERROR) {}
    glBindTexture(GL_TEXTURE_2D, 0);
    if (glGetError() != GL_NO_ERROR || glGetError() != GL_NO_ERROR) nBad |= 1;
    glBindTexture(0x1234, 0);
    if (glGetError() != GL_INVALID_ENUM || glGetError() != GL_NO_ERROR) nBad |= 2;
    glUseProgram(0x7777);
    glFlush();
    for (i = 0; i < 1000; i++) glClearColor(0, 0, 0, 1);    // fills the buffer several times
    if (glGetError() != GL_INVALID_VALUE || glGetError() != GL_NO_ERROR) nBad |= 4;
    glViewport(0, 0, -1, 1);
    if (glGetError() != GL_INVALID_VALUE || glGetError() != GL_NO_ERROR) nBad |= 8;
    glClear(1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (glGetError() != GL_INVALID_VALUE || glGetError() != GL_NO_ERROR) nBad |= 16;
    if (nBad != 0) Log(L"errors: glGetError wrong (cases %x)\r\n", nBad);
    return nBad == 0;
}

// The firmware compiles when the program is linked: a broken shader gets
// GL_COMPILE_STATUS 1 and the log "Compiled", and the link fails
static BOOL TestErrors(void)
{
    static const char *s_vs = s_vsPlain;
    static const char *s_fs = "precision mediump float;\n"
        "void main() { gl_FragColor = nonsense; }\n";
    TARGET t;
    char szLog[256] = "";
    GLuint vs, fs, prog;
    GLint fLinked = 1;
    GLenum e;
    BOOL fOk = FALSE;

    if (TargetCreate(&t, 16, 16)) {
        vs = glCreateShader(GL_VERTEX_SHADER);
        fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(vs, 1, &s_vs, NULL);
        glShaderSource(fs, 1, &s_fs, NULL);
        glCompileShader(vs);
        glCompileShader(fs);
        prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glGetProgramiv(prog, GL_LINK_STATUS, &fLinked);
        glGetProgramInfoLog(prog, sizeof(szLog), NULL, szLog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glDeleteProgram(prog);
        while (glGetError() != GL_NO_ERROR) {}
        glEnable(0x1234);
        e = glGetError();
        fOk = !fLinked && szLog[0] != 0 && e == GL_INVALID_ENUM && glGetError() == GL_NO_ERROR &&
            TestErrorChecks();
        for (char *q = szLog; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
        Log(L"errors: broken program: \"%S\"; bad glEnable: %x\r\n", szLog, e);
    }
    TargetDestroy(&t);
    return fOk;
}

static volatile LONG g_nThreadFrames;

static DWORD WINAPI ThreadProc(LPVOID pv)
{
    static const GLfloat s_v[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    int id = (int)pv, i, cx = 64 + 32 * id;
    TARGET t;
    GLuint prog;
    DWORD dwBad = 1;

    if (TargetCreate(&t, cx, cx) && (prog = Program(s_vsPlain, s_fsColor)) != 0) {
        GLint color = glGetUniformLocation(prog, "color");
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, s_v);
        glEnableVertexAttribArray(0);
        dwBad = 0;
        for (i = 0; i < 40; i++) {
            int r = id ? 255 : i * 6, g = id ? i * 6 : 255;
            BYTE *p;
            glUniform4f(color, r / 255.0f, g / 255.0f, 0, 1);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            p = ReadBack(&t);
            if (p == NULL || !Near(p, r, g, 0, 255, 1) ||
                !Near(p + (cx * cx - 1) * 4, r, g, 0, 255, 1)) dwBad++;
            free(p);
            InterlockedIncrement(&g_nThreadFrames);
        }
        if (!NoGlError(L"thread")) dwBad++;
        glDeleteProgram(prog);
    }
    TargetDestroy(&t);
    eglReleaseThread();
    return dwBad;
}

static BOOL TestThreads(void)
{
    HANDLE h[2];
    DWORD dwBad = 0, dw;
    int i;

    g_nThreadFrames = 0;
    for (i = 0; i < 2; i++) h[i] = CreateThread(NULL, 0, ThreadProc, (LPVOID)i, 0, NULL);
    for (i = 0; i < 2; i++) {
        if (h[i] == NULL) {
            dwBad++;
            continue;
        }
        WaitForSingleObject(h[i], INFINITE);
        GetExitCodeThread(h[i], &dw);
        dwBad += dw;
        CloseHandle(h[i]);
    }
    Log(L"threads: %d frames, %u wrong\r\n", g_nThreadFrames, dwBad);
    return dwBad == 0 && g_nThreadFrames == 80;
}

//------------------------------------------------------------------------------

static void Info(void)
{
    TARGET t;
    GLint n = 0;

    if (TargetCreate(&t, 16, 16)) {
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &n);
        Log(L"EGL:  %S, %S\r\n", eglQueryString(t.dpy, EGL_VENDOR),
            eglQueryString(t.dpy, EGL_VERSION));
        Log(L"GL:   %S, %S, textures up to %d\r\n", glGetString(GL_RENDERER),
            glGetString(GL_VERSION), n);
        Log(L"GLSL: %S\r\n", glGetString(GL_SHADING_LANGUAGE_VERSION));
        Log(L"extensions: %S\r\n", glGetString(GL_EXTENSIONS));
    }
    TargetDestroy(&t);
}

static int Hold(void)
{
    TARGET t;
    GLuint tex[4];
    BYTE *p = (BYTE *)calloc(1024 * 1024, 4);
    int i;

    if (p == NULL || !TargetCreate(&t, 1024, 1024)) return 1;
    glGenTextures(4, tex);
    for (i = 0; i < 4; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1024, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, p);
    }
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    Log(L"holding 4 textures and a surface of 4 MB each (glGetError %x)\r\n", glGetError());
    Sleep(INFINITE);
    return 1;
}

//------------------------------------------------------------------------------
// On-screen test
//

static void Box(int x, int y, int cx, int cy, float r, float g, float b, float a = 1.0f)
{
    glScissor(x, y, cx, cy);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

// Dark blue; corners white (top left), yellow (top right), cyan (bottom
// left), magenta (bottom right); a triangle with its tip up; a moving bar.
// Overlay: transparent instead of blue, and in the middle from left to right
// half transparent white, half transparent black, and white that is not
// premultiplied (which no program should draw).
static void DrawWindow(int cx, int cy, int nFrame, BOOL fOverlay)
{
    glViewport(0, 0, cx, cy);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, fOverlay ? 0.0f : 0.25f, fOverlay ? 0.0f : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glEnable(GL_SCISSOR_TEST);
    Box(0, cy - 40, 40, 40, 1, 1, 1);
    Box(cx - 40, cy - 40, 40, 40, 1, 1, 0);
    Box(0, 0, 40, 40, 0, 1, 1);
    Box(cx - 40, 0, 40, 40, 1, 0, 1);
    if (fOverlay) {
        Box(cx / 2 - 90, cy / 2 - 30, 60, 60, 0.5f, 0.5f, 0.5f, 0.5f);
        Box(cx / 2 - 30, cy / 2 - 30, 60, 60, 0, 0, 0, 0.5f);
        Box(cx / 2 + 30, cy / 2 - 30, 60, 60, 1, 1, 1, 0.5f);
    }
    Box(nFrame * 4 % cx, 50, 20, 20, 1, 0.5f, 0);
}

// cxFixed 0: an opaque surface with the size of the window
static int WindowTest(int nSeconds, int nStage, int nFps, int cxFixed, int cyFixed)
{
    // x, y, client size (0 = keep), what to do
    static const struct { LPCWSTR psz; int x, y, cx, cy; BOOL fShow, fDraw; int nInterval; BOOL fCover; } s_st[] = {
        { L"640x480 at 200,100",            200,  100, 640, 480, TRUE,  TRUE,  1 },
        { L"moved to 1000,400",             1000, 400, 640, 480, TRUE,  TRUE,  1 },
        { L"resized to 800x300",            500,  300, 800, 300, TRUE,  TRUE,  1 },
        { L"over the top left edge",       -200, -150, 640, 480, TRUE,  TRUE,  1 },
        { L"over the bottom right edge",    1500, 800, 640, 480, TRUE,  TRUE,  1 },
        { L"hidden",                        200,  100, 640, 480, FALSE, TRUE,  1 },
        { L"moved without drawing",         600,  200, 640, 480, TRUE,  FALSE, 1 },
        { L"as fast as possible",           600,  200, 640, 480, TRUE,  TRUE,  0 },
        { L"behind a grey window",          600,  200, 640, 480, TRUE,  TRUE,  1, TRUE },
        { L"1920x1080",                     0,      0, 1920, 1080, TRUE, TRUE, 1 },
    };
    static const EGLint s_config[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    static const EGLint s_context[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    static const GLfloat s_v[] = { -0.6f, -0.6f, 0.6f, -0.6f, 0.0f, 0.8f };
    const DWORD dwStyle = WS_CAPTION | WS_SYSMENU;
    WNDCLASS wc;
    HWND hWnd, hCover = NULL;
    MSG msg;
    RECT rc;
    EGLDisplay dpy;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLConfig config;
    EGLint n = 0, cxSurf = 0, cySurf = 0;
    DWORD dwStart, dwMs;
    LARGE_INTEGER liFreq, liNext, liNow;
    int i, nFrame = 0, nFirst, nFailed = 0;
    GLuint prog;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hbrBackground = (HBRUSH)GetStockObject(GRAY_BRUSH);
    wc.lpszClassName = L"glestest";
    RegisterClass(&wc);
    hWnd = CreateWindowEx(0, wc.lpszClassName, L"glestest", dwStyle, 200, 100, 640, 480, NULL,
        NULL, wc.hInstance, NULL);
    dpy = eglGetDisplay((EGLNativeDisplayType)EGL_DEFAULT_DISPLAY);
    if (cxFixed != 0 && !EglSetWindowOptions(hWnd, cxFixed, cyFixed, EGLWINDOW_ALPHA)) {
        Log(L"EglSetWindowOptions: error %u\r\nFAILED\r\n", GetLastError());
        return 1;
    }
    if (hWnd == NULL || !eglInitialize(dpy, NULL, NULL) ||
        !eglChooseConfig(dpy, s_config, &config, 1, &n) || n == 0 ||
        (surf = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)hWnd, NULL)) == EGL_NO_SURFACE ||
        (ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, s_context)) == EGL_NO_CONTEXT ||
        !eglMakeCurrent(dpy, surf, surf, ctx)) {
        Log(L"set-up of the window failed: EGL error %x, %d configs\r\nFAILED\r\n",
            eglGetError(), n);
        return 1;
    }
    if (EglSetWindowOptions(hWnd, 0, 0, 0) || GetLastError() != ERROR_BUSY) {
        Log(L"EglSetWindowOptions accepted a window with a surface\r\n");
        nFailed++;
    }
    prog = Program(s_vsPlain, s_fsColor);
    glUniform4f(glGetUniformLocation(prog, "color"), 0.0f, 0.8f, 0.0f, 1.0f);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, s_v);
    glEnableVertexAttribArray(0);

    QueryPerformanceFrequency(&liFreq);
    QueryPerformanceCounter(&liNext);
    for (i = 0; i < sizeof(s_st) / sizeof(s_st[0]); i++) {
        if (nStage != 0 && nStage != i + 1) continue;
        SetRect(&rc, 0, 0, s_st[i].cx, s_st[i].cy);
        AdjustWindowRectEx(&rc, dwStyle, FALSE, 0);
        ShowWindow(hWnd, s_st[i].fShow ? SW_SHOW : SW_HIDE);
        SetWindowPos(hWnd, HWND_TOP, s_st[i].x, s_st[i].y, rc.right - rc.left, rc.bottom - rc.top, 0);
        if (s_st[i].fShow) SetForegroundWindow(hWnd);
        if (s_st[i].fCover) hCover = CreateWindowEx(WS_EX_TOPMOST, wc.lpszClassName, L"cover",
            WS_POPUP | WS_VISIBLE, s_st[i].x - 50, s_st[i].y - 50, 800, 650, NULL, NULL,
            wc.hInstance, NULL);
        eglSwapInterval(dpy, s_st[i].nInterval);
        nFirst = nFrame;
        dwStart = GetTickCount();
        do {
            while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            if (s_st[i].fDraw) {
                GetClientRect(hWnd, &rc);
                if (cxFixed != 0) SetRect(&rc, 0, 0, cxFixed, cyFixed);
                DrawWindow(rc.right, rc.bottom, nFrame++, cxFixed != 0);
                if (nFps != 0) {
                    do QueryPerformanceCounter(&liNow); while (liNow.QuadPart < liNext.QuadPart);
                    liNext.QuadPart = liNow.QuadPart + liFreq.QuadPart / nFps;
                }
                if (!eglSwapBuffers(dpy, surf)) {
                    Log(L"eglSwapBuffers: error %x\r\n", eglGetError());
                    nFailed++;
                    break;
                }
            } else {
                Sleep(20);
            }
            dwMs = GetTickCount() - dwStart;
        } while (dwMs < (DWORD)nSeconds * 1000);
        eglQuerySurface(dpy, surf, EGL_WIDTH, &cxSurf);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &cySurf);
        GetClientRect(hWnd, &rc);
        n = (nFrame - nFirst) * 10 * 1000 / (dwMs ? dwMs : 1);
        Log(L"%s: %d.%d frames/s, surface %dx%d, client area %dx%d\r\n", s_st[i].psz, n / 10,
            n % 10, cxSurf, cySurf, rc.right, rc.bottom);
        if (cxFixed != 0) SetRect(&rc, 0, 0, cxFixed, cyFixed);
        if (cxSurf != rc.right || cySurf != rc.bottom) nFailed++;
    }
    if (!NoGlError(L"window")) nFailed++;
    glDeleteProgram(prog);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    if (!eglDestroySurface(dpy, surf)) nFailed++;
    if (hCover != NULL) DestroyWindow(hCover);
    DestroyWindow(hWnd);
    Log(nFailed ? L"FAILED\r\n" : L"PASSED (look at the screen, too)\r\n");
    return nFailed ? 1 : 0;
}

int wmain(int argc, WCHAR *argv[])
{
    int i, nLoops = 1, nFailed = 0, nSeconds = 3, nStage = 0, nFps = 0;
    int cxFixed = 0, cyFixed = 0;
    BOOL fWindow = FALSE;
    DWORD dwStart;

    for (i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-n") == 0 && i + 1 < argc) {
            nLoops = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"-hold") == 0) {
            return Hold();
        } else if (wcscmp(argv[i], L"-window") == 0) {
            fWindow = TRUE;
        } else if (wcscmp(argv[i], L"-overlay") == 0) {
            fWindow = TRUE;
            cxFixed = 640;
            cyFixed = 480;
            if (i + 2 < argc && argv[i + 1][0] != '-') {
                cxFixed = _wtoi(argv[++i]);
                cyFixed = _wtoi(argv[++i]);
            }
        } else if (wcscmp(argv[i], L"-seconds") == 0 && i + 1 < argc) {
            nSeconds = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"-stage") == 0 && i + 1 < argc) {
            nStage = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"-fps") == 0 && i + 1 < argc) {
            nFps = _wtoi(argv[++i]);
        } else {
            wprintf(L"usage: glestest [-n loops] [-hold] | {-window | -overlay [cx cy]} [-seconds n] [-stage n] [-fps n]\r\n");
            return 2;
        }
    }

    if (fWindow) return WindowTest(nSeconds, nStage, nFps, cxFixed, cyFixed);
    Info();
    dwStart = GetTickCount();
    for (i = 0; i < nLoops && nFailed == 0; i++) {
        if (!TestTriangle()) nFailed++;
        if (!TestGradient()) nFailed++;
        if (!TestBlend()) nFailed++;
        if (!TestTexture(16, 16, GL_RGBA, 4)) nFailed++;
        if (!TestTexture(33, 17, GL_RGB, 4)) nFailed++;
        if (!TestTexture(61, 53, GL_RGB, 1)) nFailed++;
        if (!TestTexture(255, 129, GL_RGBA, 8)) nFailed++;
        if (!TestTexture(512, 512, GL_RGBA, 4)) nFailed++;
        if (!TestTexture(1000, 600, GL_RGB, 4)) nFailed++;
        if (!TestBuffers()) nFailed++;
        if (!TestErrors()) nFailed++;
        if (!TestThreads()) nFailed++;
    }
    Log(L"%d of %d loops, %d tests failed, %u ms\r\n", i, nLoops, nFailed,
        GetTickCount() - dwStart);
    Log(nFailed ? L"FAILED\r\n" : L"PASSED\r\n");
    return nFailed ? 1 : 0;
}
