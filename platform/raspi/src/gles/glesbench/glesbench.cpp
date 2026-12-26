//
// CEonPi BSP: OpenGL ES benchmark for user interfaces (glesbench.exe)
//
//   glesbench [-quads n] [-size w h] [-pos x y] [-seconds n] [-noupload]
//
// Draws n (100) pictures per frame in a borderless window (1280x720): each
// 200x200 pixels, scaled from a 256x256 texture with linear filtering, half
// transparent, moving. First with eglSwapBuffers waiting for the display, then
// as fast as possible; then measures texture uploads. -pos may push the window
// partly off the screen: the GPU still draws all of it.
//
// The CPU load is that of the whole system, 100 % = one core.
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define TEX_COUNT   8
#define TEX_SIZE    256
#define QUAD_SIZE   200

static int g_cx = 1280, g_cy = 720, g_nQuads = 100, g_nSeconds = 5;
static EGLDisplay g_dpy;
static EGLSurface g_surf;
static GLuint g_tex[TEX_COUNT];
static GLint g_uRect, g_uAlpha;

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;
    wprintf(L"%s", sz);
    fflush(stdout);
    RETAILMSG(1, (L"glesbench: %s", sz));
}

static double Now(void)
{
    LARGE_INTEGER t, f;

    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static DWORD IdleMs(void)
{
    DWORD i, dw, dwSum = 0;

    for (i = 1; i <= CeGetTotalProcessors(); i++) if (CeGetIdleTimeEx(i, &dw)) dwSum += dw;
    return dwSum;
}

static BOOL InitGl(void)
{
    static const char *s_vs =
        "attribute vec2 pos;\n"
        "uniform vec4 rect;\n"
        "varying vec2 uv;\n"
        "void main() { gl_Position = vec4(rect.xy + pos * rect.zw, 0.0, 1.0); uv = pos; }\n";
    static const char *s_fs =
        "precision mediump float;\n"
        "varying vec2 uv;\n"
        "uniform sampler2D tex;\n"
        "uniform float alpha;\n"
        "void main() { gl_FragColor = texture2D(tex, uv) * alpha; }\n";
    static const GLfloat s_quad[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    static DWORD s_pix[TEX_SIZE * TEX_SIZE];
    GLuint prog = glCreateProgram(), sh, vbo;
    GLint fOk = 0;
    int i, x, y;

    sh = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(sh, 1, &s_vs, NULL);
    glCompileShader(sh);
    glAttachShader(prog, sh);
    sh = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(sh, 1, &s_fs, NULL);
    glCompileShader(sh);
    glAttachShader(prog, sh);
    glBindAttribLocation(prog, 0, "pos");
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &fOk);
    if (!fOk) return FALSE;
    glUseProgram(prog);
    g_uRect = glGetUniformLocation(prog, "rect");
    g_uAlpha = glGetUniformLocation(prog, "alpha");
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(s_quad), s_quad, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);

    glGenTextures(TEX_COUNT, g_tex);
    for (i = 0; i < TEX_COUNT; i++) {
        for (y = 0; y < TEX_SIZE; y++) for (x = 0; x < TEX_SIZE; x++)
            s_pix[y * TEX_SIZE + x] = 0xFF000000 | (((x ^ y) & 16) ? 0x404040 : 0) |
                ((i & 1) ? x : 40) | (((i & 2) ? y : 40) << 8) | (((i & 4) ? 255 - x : 40) << 16);
        glBindTexture(GL_TEXTURE_2D, g_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_SIZE, TEX_SIZE, 0, GL_RGBA,
            GL_UNSIGNED_BYTE, s_pix);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glViewport(0, 0, g_cx, g_cy);
    glClearColor(0.0f, 0.0f, 0.3f, 1.0f);
    return TRUE;
}

static void Frame(float t)
{
    const float w = 2.0f * QUAD_SIZE / g_cx, h = 2.0f * QUAD_SIZE / g_cy;
    int i;

    glClear(GL_COLOR_BUFFER_BIT);
    for (i = 0; i < g_nQuads; i++) {
        float x = 0.5f + 0.5f * (float)sin(t * 0.5f + i * 1.7f);
        float y = 0.5f + 0.5f * (float)cos(t * 0.4f + i * 2.3f);
        glBindTexture(GL_TEXTURE_2D, g_tex[i % TEX_COUNT]);
        glUniform4f(g_uRect, -1.0f + x * (2.0f - w), -1.0f + y * (2.0f - h), w, h);
        glUniform1f(g_uAlpha, 0.5f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

static BOOL Run(LPCWSTR psz, int nInterval)
{
    double tStart, tLast, t, tWorst = 0;
    DWORD dwIdle;
    int n = 0, nLate = 0;
    MSG msg;

    eglSwapInterval(g_dpy, nInterval);
    // Without the start: buffers and shader variants are made here
    for (n = 0; n < 5; n++) {
        Frame(0);
        eglSwapBuffers(g_dpy, g_surf);
    }
    glFinish();
    n = 0;
    dwIdle = IdleMs();
    tStart = tLast = Now();
    do {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
        Frame((float)((tLast - tStart) / 1000.0));
        if (!eglSwapBuffers(g_dpy, g_surf)) return FALSE;
        t = Now();
        if (t - tLast > tWorst) tWorst = t - tLast;
        if (t - tLast > 25.0) nLate++;
        tLast = t;
        n++;
    } while (tLast - tStart < g_nSeconds * 1000.0);
    dwIdle = IdleMs() - dwIdle;
    t = tLast - tStart;
    Log(L"%s: %.1f frames/s, longest frame %.1f ms, %d over 25 ms, CPU load %.0f %%\r\n", psz,
        n * 1000.0 / t, tWorst, nLate, 100.0 * CeGetTotalProcessors() - dwIdle * 100.0 / t);
    return glGetError() == GL_NO_ERROR;
}

static BOOL Upload(int cx, int cy)
{
    BYTE *p = (BYTE *)malloc(cx * cy * 4);
    BYTE pix[4];
    double tStart, t;
    GLuint tex;
    int n = 0;

    if (p == NULL) return FALSE;
    memset(p, 0x80, cx * cy * 4);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cx, cy, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glUniform4f(g_uRect, -1.0f, -1.0f, 0.1f, 0.1f);
    glFinish();
    tStart = Now();
    do {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cx, cy, GL_RGBA, GL_UNSIGNED_BYTE, p);
        // Draw with it, so that the conversion to the GPU's layout counts
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        n++;
        if (n % 4 == 0) glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pix);
        t = Now() - tStart;
    } while (t < 1000.0 || n % 4 != 0);
    Log(L"upload %dx%d: %.1f ms each, %.0f MB/s\r\n", cx, cy, t / n,
        (double)n * cx * cy * 4 / 1048576.0 * 1000.0 / t);
    glDeleteTextures(1, &tex);
    free(p);
    return glGetError() == GL_NO_ERROR;
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

int wmain(int argc, WCHAR *argv[])
{
    static const EGLint s_config[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    static const EGLint s_context[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    int i, x = 0, y = 0;
    BOOL fUpload = TRUE, fOk;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLConfig config;
    EGLint n = 0;
    WNDCLASS wc;
    HWND hWnd;

    for (i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-quads") == 0 && i + 1 < argc) g_nQuads = _wtoi(argv[++i]);
        else if (wcscmp(argv[i], L"-seconds") == 0 && i + 1 < argc) g_nSeconds = _wtoi(argv[++i]);
        else if (wcscmp(argv[i], L"-noupload") == 0) fUpload = FALSE;
        else if (wcscmp(argv[i], L"-size") == 0 && i + 2 < argc) {
            g_cx = _wtoi(argv[++i]);
            g_cy = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"-pos") == 0 && i + 2 < argc) {
            x = _wtoi(argv[++i]);
            y = _wtoi(argv[++i]);
        } else {
            wprintf(L"usage: glesbench [-quads n] [-size w h] [-pos x y] [-seconds n] [-noupload]\r\n");
            return 2;
        }
    }

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"glesbench";
    RegisterClass(&wc);
    hWnd = CreateWindowEx(WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName, L"glesbench",
        WS_POPUP | WS_VISIBLE, x, y, g_cx, g_cy, NULL, NULL, wc.hInstance, NULL);
    g_dpy = eglGetDisplay((EGLNativeDisplayType)EGL_DEFAULT_DISPLAY);
    if (hWnd == NULL || !eglInitialize(g_dpy, NULL, NULL) ||
        !eglChooseConfig(g_dpy, s_config, &config, 1, &n) || n == 0 ||
        (g_surf = eglCreateWindowSurface(g_dpy, config, (EGLNativeWindowType)hWnd, NULL)) == EGL_NO_SURFACE ||
        (ctx = eglCreateContext(g_dpy, config, EGL_NO_CONTEXT, s_context)) == EGL_NO_CONTEXT ||
        !eglMakeCurrent(g_dpy, g_surf, g_surf, ctx) || !InitGl()) {
        Log(L"set-up failed: EGL error %x\r\n", eglGetError());
        return 1;
    }
    Log(L"%d quads of %dx%d in %dx%d, blended\r\n", g_nQuads, QUAD_SIZE, QUAD_SIZE, g_cx, g_cy);
    fOk = Run(L"display rate", 1) && Run(L"unlimited", 0);
    if (fOk && fUpload) fOk = Upload(256, 256) && Upload(512, 512) && Upload(1280, 720);
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(g_dpy, ctx);
    eglDestroySurface(g_dpy, g_surf);
    DestroyWindow(hWnd);
    if (!fOk) Log(L"FAILED\r\n");
    return fOk ? 0 : 1;
}
