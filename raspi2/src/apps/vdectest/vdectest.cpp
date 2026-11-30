//
// vdectest.cpp - hardware video decode test (src\apps\vdectest, vdectest.exe)
//
// Milestone H3 of the hardware decode plan: proves the path from a CE
// application to the VideoCore's MMAL video decoder:
//   vdectest.exe -> vcmmal.lib -> VCQ1: (vchiq.dll) -> VCHIQ -> firmware
//
// "vdectest" or "vdectest -probe":
//   1. allocates and frees a 1 MB zero-copy block (VCQ1: MEM_ALLOC/FREE),
//   2. creates the "ril.video_decode" component,
//   3. prints its control, input and output ports,
//   4. reads the encodings the input port supports,
//   5. commits each input format we care about (H.264, MPEG-4, H.263,
//      MPEG-2, VC-1, WMV3) at 1920x1080 and prints what the output port
//      then asks for,
//   6. destroys the component.
// Every result goes to the debug output (KITL) as lines starting with
// "vdectest:"; a message box says when it is done.
//
// Milestone H5: "vdectest [options] FILE" decodes FILE with the hardware
// decoder and shows it full screen on vc4disp's video overlay, zero copy
// end to end (vdecplay.cpp). FILE is an MP4/MOV (H.264, MPEG-4 Part 2,
// H.263; mp4read.cpp) or an elementary stream by extension (.h264 .264
// .m4v .263 .m2v .mpv .vc1). Options:
//   -nodisplay   decode only (decoder speed; frames go straight back)
//   -avc         H.264 from MP4 as avcC + length-prefixed NAL units
//                (default: converted to Annex B start codes)
//   -fps N       frame rate of elementary streams (default 25)
//   -t SECONDS   stop after this long
//   -inbufs N    input buffers (default 10), -outbufs N (default: the
//                decoder's number + 10, as FFmpeg)
// Esc stops. Statistics every 5 s in the debug output.
//
// Milestone H6 (robustness) options:
//   -loop N      play N times in all, flushing the decoder and starting
//                again at the end (0 = until Esc)
//   -seek S      seek test (MP4): every S seconds jump to another key frame
//                (spread over the file, forwards and backwards)
//   -flushdisable  restart by disabling/enabling the ports instead of
//                PORT_ACTION_FLUSH
//   -hold        keep the last frame on screen until Esc
//   -runs N      the whole playback N times (decoder, memory and VCQ1:
//                handle set up and torn down each time). Esc ends the series.
// A memory report (vcmem.cpp) is logged before the first and after every
// run: a leak shows as numbers that keep moving.
//
// Optional image component: set BSP_VDECTEST=1 (catalog item "Hardware
// video decode test (vdectest.exe)"). Needs vchiq.dll (BSP_VCHIQ=1).
//

#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <vcmmal.h>
#include "vdectest.h"

#define PROBE_MEM_BYTES     (1024 * 1024)
#define PROBE_WIDTH         1920
#define PROBE_HEIGHT        1080
#define RUN_SETTLE_MS       1000    // after a run: the VideoCore's RELEASED arrive

static int g_nErrors;


static void FourccText(DWORD fcc, char *psz)
{
    int i;

    for (i = 0; i < 4; i++) {
        char c = (char)((fcc >> (8 * i)) & 0xFF);
        psz[i] = (c >= 32 && c < 127) ? c : '.';
    }
    psz[4] = '\0';
}

static BOOL Check(MMAL_STATUS_T status, const char *pszWhat)
{
    if (status == MMAL_SUCCESS) return TRUE;
    Log("vdectest: %s failed: %s (%d)", pszWhat, VcMmalStatusName(status), status);
    g_nErrors++;
    return FALSE;
}

static void LogPort(const char *pszName, const VCMMAL_PORT *pPort)
{
    char enc[5], var[5];

    FourccText(pPort->format.encoding, enc);
    FourccText(pPort->format.encoding_variant, var);
    Log("vdectest: %s port: handle %u, enabled %u, buffers num min %u rec %u, "
        "size min %u rec %u, align %u, capabilities 0x%x",
        pszName, pPort->hPort, pPort->port.is_enabled, pPort->port.buffer_num_min,
        pPort->port.buffer_num_recommended, pPort->port.buffer_size_min,
        pPort->port.buffer_size_recommended, pPort->port.buffer_alignment_min,
        pPort->port.capabilities);
    Log("vdectest: %s format: type %u, encoding '%s' variant '%s', flags 0x%x, "
        "%ux%u crop %d,%d %dx%d, frame rate %d/%d, extradata %u",
        pszName, pPort->format.type, enc, var, pPort->format.flags,
        pPort->es.video.width, pPort->es.video.height, pPort->es.video.crop.x,
        pPort->es.video.crop.y, pPort->es.video.crop.width, pPort->es.video.crop.height,
        pPort->es.video.frame_rate.num, pPort->es.video.frame_rate.den,
        pPort->format.extradata_size);
}

static void ProbeMemory(VCMMAL *pMmal)
{
    VCHIQ_MEM_INFO info;
    DWORD *p, i, nBad = 0;

    if (!Check(VcMmalMemAlloc(pMmal, PROBE_MEM_BYTES, &info), "MEM_ALLOC")) return;
    Log("vdectest: memory: id %u, %u bytes at 0x%08x, bus 0x%08x, vc handle 0x%08x",
        info.dwId, info.cbSize, (DWORD)info.pvUser, info.dwBusAddr, info.dwVcHandle);

    // Our mapping must work both ways
    p = (DWORD *)info.pvUser;
    for (i = 0; i < info.cbSize / sizeof(DWORD); i++) p[i] = i ^ 0x5A5A5A5A;
    for (i = 0; i < info.cbSize / sizeof(DWORD); i++) {
        if (p[i] != (i ^ 0x5A5A5A5A)) nBad++;
    }
    Log("vdectest: memory: write/read check %s (%u bad words)", nBad ? "FAILED" : "ok",
        nBad);
    if (nBad) g_nErrors++;

    Check(VcMmalMemFree(pMmal, info.dwId), "MEM_FREE");
}

static void ProbeEncodings(VCMMAL *pMmal, const VCMMAL_PORT *pInput)
{
    DWORD list[64], cb = sizeof(list), i, n;
    char enc[5], line[200];
    int pos;

    if (!Check(VcMmalPortParamGet(pMmal, pInput, MMAL_PARAMETER_SUPPORTED_ENCODINGS,
        list, &cb), "get SUPPORTED_ENCODINGS")) {
        return;
    }
    n = min(cb, sizeof(list)) / sizeof(DWORD);
    pos = 0;
    line[0] = '\0';
    for (i = 0; i < n; i++) {
        FourccText(list[i], enc);
        if (strchr(enc, '.') != NULL) {
            // Not printable (e.g. a numeric code): show the value
            pos += _snprintf(line + pos, sizeof(line) - pos - 1, " 0x%08x", list[i]);
        } else {
            pos += _snprintf(line + pos, sizeof(line) - pos - 1, " %s", enc);
        }
        if (pos > (int)sizeof(line) - 8 || i == n - 1) {
            Log("vdectest: input encodings (%u):%s", n, line);
            pos = 0;
            line[0] = '\0';
        }
    }
}

static void ProbeFormat(VCMMAL *pMmal, DWORD hComponent, DWORD dwEncoding,
    const char *pszName)
{
    VCMMAL_PORT input, output;
    MMAL_STATUS_T status;
    char enc[5];

    if (!Check(VcMmalPortGet(pMmal, hComponent, MMAL_PORT_TYPE_INPUT, 0, &input),
        "input port info")) {
        return;
    }

    // As FFmpeg mmaldec sets up the decoder input
    input.format.type = MMAL_ES_TYPE_VIDEO;
    input.format.encoding = dwEncoding;
    input.format.encoding_variant = 0;
    input.format.flags = MMAL_ES_FORMAT_FLAG_FRAMED;
    input.format.extradata_size = 0;
    input.es.video.width = (PROBE_WIDTH + 31) & ~31;
    input.es.video.height = (PROBE_HEIGHT + 15) & ~15;
    input.es.video.crop.x = 0;
    input.es.video.crop.y = 0;
    input.es.video.crop.width = PROBE_WIDTH;
    input.es.video.crop.height = PROBE_HEIGHT;
    input.es.video.frame_rate.num = 0;
    input.es.video.frame_rate.den = 1;
    input.es.video.par.num = 1;
    input.es.video.par.den = 1;

    status = VcMmalPortSet(pMmal, &input);
    if (status != MMAL_SUCCESS) {
        Log("vdectest: %s input format refused: %s (%d)", pszName,
            VcMmalStatusName(status), status);
        return;
    }
    if (!Check(VcMmalPortGet(pMmal, hComponent, MMAL_PORT_TYPE_OUTPUT, 0, &output),
        "output port info")) {
        return;
    }
    FourccText(output.format.encoding, enc);
    Log("vdectest: %s accepted: input buffers %u x %u bytes (min %u x %u); output "
        "'%s' %ux%u, buffers %u x %u bytes (min %u x %u)", pszName,
        input.port.buffer_num_recommended, input.port.buffer_size_recommended,
        input.port.buffer_num_min, input.port.buffer_size_min, enc,
        output.es.video.width, output.es.video.height,
        output.port.buffer_num_recommended, output.port.buffer_size_recommended,
        output.port.buffer_num_min, output.port.buffer_size_min);
}

static void Probe(void)
{
    static const struct {
        DWORD dwEncoding;
        const char *pszName;
    } s_formats[] = {
        { MMAL_ENCODING_H264, "H.264" },
        { MMAL_ENCODING_MP4V, "MPEG-4" },
        { MMAL_ENCODING_H263, "H.263" },
        { MMAL_ENCODING_MP2V, "MPEG-2" },
        { MMAL_ENCODING_WVC1, "VC-1 (WVC1)" },
        { MMAL_ENCODING_WMV3, "VC-1 Simple/Main (WMV3)" },
    };
    VCMMAL *pMmal;
    VCMMAL_COMPONENT comp;
    VCMMAL_PORT control, input, output;
    DWORD dwStart = GetTickCount();
    int i;

    if (!Check(VcMmalOpen(&pMmal), "open MMAL")) return;
    Log("vdectest: MMAL service open (%u ms)", GetTickCount() - dwStart);

    ProbeMemory(pMmal);

    dwStart = GetTickCount();
    if (Check(VcMmalComponentCreate(pMmal, "ril.video_decode", &comp),
        "create ril.video_decode")) {
        Log("vdectest: ril.video_decode: handle %u, %u inputs, %u outputs, %u clocks "
            "(%u ms)", comp.hComponent, comp.nInputs, comp.nOutputs, comp.nClocks,
            GetTickCount() - dwStart);

        if (Check(VcMmalPortGet(pMmal, comp.hComponent, MMAL_PORT_TYPE_CONTROL, 0,
            &control), "control port info")) {
            LogPort("control", &control);
        }
        if (Check(VcMmalPortGet(pMmal, comp.hComponent, MMAL_PORT_TYPE_INPUT, 0,
            &input), "input port info")) {
            LogPort("input", &input);
            ProbeEncodings(pMmal, &input);
        }
        if (Check(VcMmalPortGet(pMmal, comp.hComponent, MMAL_PORT_TYPE_OUTPUT, 0,
            &output), "output port info")) {
            LogPort("output", &output);
        }

        for (i = 0; i < (int)(sizeof(s_formats) / sizeof(s_formats[0])); i++)
            ProbeFormat(pMmal, comp.hComponent, s_formats[i].dwEncoding,
                s_formats[i].pszName);

        Check(VcMmalComponentDestroy(pMmal, comp.hComponent), "destroy");
    }

    VcMmalClose(pMmal);
}

// Splits the command line into arguments ("..." keeps spaces)
static int SplitArgs(LPWSTR pszLine, LPWSTR *argv, int maxArgs)
{
    int argc = 0;
    WCHAR *p = pszLine;

    while (p != NULL && *p != L'\0' && argc < maxArgs) {
        while (*p == L' ' || *p == L'\t') p++;
        if (*p == L'\0') break;
        if (*p == L'"') {
            argv[argc++] = ++p;
            while (*p != L'\0' && *p != L'"') p++;
        } else {
            argv[argc++] = p;
            while (*p != L'\0' && *p != L' ' && *p != L'\t') p++;
        }
        if (*p != L'\0') *p++ = L'\0';
    }
    return argc;
}

static void Usage(void)
{
    Log("vdectest: usage: vdectest [-probe]");
    Log("vdectest:        vdectest [-nodisplay] [-avc] [-fps N] [-t SECONDS] "
        "[-inbufs N] [-outbufs N] [-loop N] [-seek S] [-flushdisable] [-hold] [-runs N] FILE");
    Log("vdectest: FILE: .mp4/.mov/.m4v-in-MP4 (H.264, MPEG-4, H.263), or an elementary "
        "stream: .h264 .264 .m4v .263 .m2v .mpv .vc1");
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine,
    int nCmdShow)
{
    WCHAR msg[256], wszError[160];
    LPWSTR argv[16];
    int argc, i;
    PLAY_OPTIONS opt;
    char szError[160];
    BOOL fProbe = FALSE, fOk;
    DWORD nRuns = 1, r;
    char szWhen[32];

    (void)hInstance;
    (void)hPrevInstance;
    (void)nCmdShow;

    memset(&opt, 0, sizeof(opt));
    opt.dwFpsNum = 25000;
    opt.dwFpsDen = 1000;
    opt.nInBufs = 10;
    opt.nOutBufs = 0;          // 0 = the decoder's number + 10 (vdecplay.cpp)
    argc = SplitArgs(lpCmdLine, argv, 16);
    for (i = 0; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"-probe")) {
            fProbe = TRUE;
        } else if (!_wcsicmp(argv[i], L"-nodisplay")) {
            opt.fNoDisplay = TRUE;
        } else if (!_wcsicmp(argv[i], L"-avc")) {
            opt.fAvc = TRUE;
        } else if (!_wcsicmp(argv[i], L"-fps") && i + 1 < argc) {
            // e.g. 25 or 29.97
            double fps = wcstod(argv[++i], NULL);
            if (fps > 0.5 && fps < 500) opt.dwFpsNum = (DWORD)(fps * 1000 + 0.5);
        } else if (!_wcsicmp(argv[i], L"-t") && i + 1 < argc) {
            opt.dwSeconds = (DWORD)_wtoi(argv[++i]);
        } else if (!_wcsicmp(argv[i], L"-inbufs") && i + 1 < argc) {
            opt.nInBufs = (DWORD)_wtoi(argv[++i]);
        } else if (!_wcsicmp(argv[i], L"-outbufs") && i + 1 < argc) {
            opt.nOutBufs = (DWORD)_wtoi(argv[++i]);
        } else if (!_wcsicmp(argv[i], L"-loop") && i + 1 < argc) {
            opt.fLoop = TRUE;
            opt.nLoops = (DWORD)_wtoi(argv[++i]);
        } else if (!_wcsicmp(argv[i], L"-seek") && i + 1 < argc) {
            opt.dwSeekSec = (DWORD)_wtoi(argv[++i]);
        } else if (!_wcsicmp(argv[i], L"-flushdisable")) {
            opt.fFlushDisable = TRUE;
        } else if (!_wcsicmp(argv[i], L"-hold")) {
            opt.fHold = TRUE;
        } else if (!_wcsicmp(argv[i], L"-runs") && i + 1 < argc) {
            nRuns = (DWORD)_wtoi(argv[++i]);
            if (nRuns < 1) nRuns = 1;
        } else if (argv[i][0] == L'-') {
            Usage();
            return 2;
        } else {
            opt.pszFile = argv[i];
        }
    }
    if (opt.nOutBufs != 0 && opt.nOutBufs < 3) opt.nOutBufs = 3;
    if (opt.nInBufs < 2) opt.nInBufs = 2;

    if (opt.pszFile != NULL && !fProbe) {
        MemReport("before");
        fOk = TRUE;
        for (r = 1; r <= nRuns && fOk; r++) {
            if (nRuns > 1) {
                Log("vdectest: run %u of %u: playing %S", r, nRuns, opt.pszFile);
            } else {
                Log("vdectest: playing %S", opt.pszFile);
            }
            fOk = PlayFile(&opt, szError, sizeof(szError));
            if (!fOk) Log("vdectest: FAILED: %s", szError);
            Sleep(RUN_SETTLE_MS);
            _snprintf(szWhen, sizeof(szWhen) - 1, "after run %u", r);
            szWhen[sizeof(szWhen) - 1] = '\0';
            MemReport(szWhen);
            if (PlayStoppedByUser()) break;
        }
        if (!fOk) {
            for (i = 0; szError[i] != '\0' && i < 159; i++) wszError[i] = (WCHAR)(BYTE)szError[i];
            wszError[i] = L'\0';
            wsprintf(msg, L"Playback failed (run %u):\r\n%s", r - 1, wszError);
            MessageBox(NULL, msg, L"vdectest", MB_OK | MB_ICONWARNING);
            return 1;
        }
        Log("vdectest: done");
        return 0;
    }

    Log("vdectest: probe start");
    Probe();
    Log("vdectest: probe done, %d errors", g_nErrors);

    wsprintf(msg, L"Probe done, %d errors.\r\nDetails are in the debug output.",
        g_nErrors);
    MessageBox(NULL, msg, L"vdectest", MB_OK | (g_nErrors ? MB_ICONWARNING :
        MB_ICONINFORMATION));
    return g_nErrors ? 1 : 0;
}
