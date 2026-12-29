//
// vcdecoder.h - VideoCore MMAL video decoder for the DirectShow filter (CEonPi)
//
// The decode core of vdectest (src\apps\vdectest\vdecplay.cpp, verified in
// H5/H6) as a class: ril.video_decode with zero-copy input and output
// buffers in VCQ1: memory, I420 output, the same flow control, format change
// handling, flush (PORT_ACTION_FLUSH) and end of stream.
//
// Threads: Send/SendEos/Flush come from the filter's streaming thread,
// TakeFrame/ReturnFrame/Service from its output thread. Send blocks while the
// decoder has no room (back pressure to the upstream filter) until hAbort is
// set. Flush must not run while Send is inside the decoder: the filter
// serialises them (its receive lock).
//
#ifndef __VCDECODER_H
#define __VCDECODER_H

#include <windows.h>
#include <vcmmal.h>

#define VCDEC_MAX_IN        16
#define VCDEC_MAX_OUT       16

typedef struct {
    int index;                  // output buffer (ReturnFrame / ReturnFrameGen)
    DWORD poolGen;              // output pool generation (for async zero-copy return)
    const BYTE *pData;          // I420: Y pitch x height, then U, V (pitch/2)
    DWORD busAddr;              // VideoCore bus address of Y plane
    LONGLONG pts;               // us, or MMAL_TIME_UNKNOWN
    DWORD flags;                // MMAL_BUFFER_HEADER_FLAG_*
} VCDEC_FRAME;

class CVcDecoder
{
public:
    CVcDecoder();
    ~CVcDecoder();

    // dwEncoding: MMAL_ENCODING_*; width/height from the container (the
    // decoder reports the real size); cbMaxInput: largest input sample
    // expected (0 = unknown)
    HRESULT Open(DWORD dwEncoding, DWORD dwWidth, DWORD dwHeight, DWORD cbMaxInput);
    void Close();
    BOOL IsOpen() const { return m_pMmal != NULL; }

    // One input sample. fFrame: it is one whole frame (FRAME_END); larger
    // than an input buffer it is split. Blocks until there is room or
    // hAbort is signalled (returns S_FALSE then).
    HRESULT Send(const BYTE *p, DWORD cb, LONGLONG ptsUs, BOOL fFrame, BOOL fKey, HANDLE hAbort);
    // Stream input without frame boundaries (the MPEG demultiplexers' ~2 KB
    // pack chunks): chunks are packed into one input buffer, which is sent
    // when a chunk with a time arrives (so a buffer holds about one frame
    // and keeps its pts), when VCDEC_PACK_BYTES are filled, at end of stream
    // or before a Send. One MMAL buffer per chunk limited 8 Mbit/s MPEG-2 to
    // ~15 fps (10 buffers in flight = 20 KB, a VCHIQ round trip each).
    HRESULT SendChunk(const BYTE *p, DWORD cb, LONGLONG ptsUs, BOOL fKey, HANDLE hAbort);
    HRESULT SendPending();
    HRESULT SendEos(HANDLE hAbort);

    // Every buffer back from the decoder, decoded frames dropped
    HRESULT Flush();

    // Output thread: Service handles a pending format change; TakeFrame
    // pops the next decoded frame; ReturnFrame / ReturnFrameGen gives its
    // buffer back (ReturnFrameGen is safe from any thread and ignores stale
    // pool generations after Close or buffer reallocation).
    void Service();
    BOOL TakeFrame(VCDEC_FRAME *pFrame);
    void ReturnFrame(int index);
    void ReturnFrameGen(int index, DWORD poolGen);

    BOOL EosReceived() const { return m_fEosReceived; }
    BOOL ErrorReported() const { return m_nErrorEvents != 0; }
    HANDLE Event() const { return m_hEvent; }

    // Output geometry (valid after Open; updated by format changes)
    DWORD Width() const { return m_fmtW; }
    DWORD Height() const { return m_fmtH; }
    DWORD Pitch() const { return m_fmtPitch; }
    const MMAL_RECT_T &Crop() const { return m_crop; }
    const MMAL_RATIONAL_T &Par() const { return m_par; }
    DWORD FormatChanges() const { return m_nFormatChanges; }
    DWORD Decoded() const { return m_nDecoded; }

    // MMAL receive thread
    void OnBuffer(const MMAL_WORKER_BUFFER_FROM_HOST_MSG *pMsg);
    void OnEvent(const MMAL_WORKER_EVENT_TO_HOST_MSG *pMsg, DWORD cbMsg);

private:
    enum { OB_FREE, OB_DECODER, OB_READY, OB_TAKEN };

    struct INBUF {
        VCHIQ_MEM_INFO mem;
        BOOL fBusy;
    };
    struct OUTBUF {
        VCHIQ_MEM_INFO mem;
        int state;
        LONGLONG pts;
        DWORD flags;
    };

    int TakeInput(HANDLE hAbort);
    BOOL SendInputBuf(int i, DWORD cb, DWORD flags, LONGLONG pts);
    void DropPending();
    BOOL SendOutput(int i);
    BOOL MayFeed();
    DWORD WaitReturned(BOOL fInput);
    DWORD CountTaken();
    DWORD WaitTaken(DWORD dwTimeoutMs);
    void FreeOutputBuffers();
    void SetGeometry(const MMAL_ES_SPECIFIC_FORMAT_T *es);
    BOOL HandleFormatChange();

    VCMMAL *m_pMmal;
    VCMMAL_COMPONENT m_comp;
    VCMMAL_PORT m_ctl, m_in, m_out;
    BOOL m_fInEnabled, m_fOutEnabled, m_fCompEnabled;
    DWORD m_dwEncoding;

    INBUF m_inb[VCDEC_MAX_IN];
    DWORD m_nIn, m_cbIn;
    int m_iPend;                // SendChunk: input buffer being filled, -1 none
    DWORD m_cbPend;
    LONGLONG m_ptsPend;
    BOOL m_fKeyPend;
    OUTBUF m_outb[VCDEC_MAX_OUT];
    DWORD m_nOut, m_cbOut;

    CRITICAL_SECTION m_cs;      // buffer states, queue (shared with OnBuffer)
    CRITICAL_SECTION m_csPort;  // port actions: Send vs format change vs flush
    HANDLE m_hEvent;            // auto-reset: something came back (output thread)
    HANDLE m_hInEvent;          // auto-reset: the same, for Send/Flush waits
    DWORD m_readyQ[VCDEC_MAX_OUT];
    DWORD m_qHead, m_qCount;
    BOOL m_fFmtPending;
    BYTE m_fmt[256];
    DWORD m_cbFmt;
    volatile BOOL m_fEosReceived;
    volatile BOOL m_fFlushing;
    volatile LONG m_nErrorEvents;
    DWORD m_nDecoded;
    DWORD m_nFormatChanges;

    DWORD m_fmtW, m_fmtH, m_fmtPitch;
    MMAL_RECT_T m_crop;
    MMAL_RATIONAL_T m_par;
    DWORD m_dwPoolGen;
};

#endif
