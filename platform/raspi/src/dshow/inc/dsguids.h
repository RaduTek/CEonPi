//
// dsguids.h - CLSIDs of the CEonPi DirectShow filters
//
// Include <initguid.h> before this header in exactly one file of each DLL.
// The same CLSIDs appear in files\platform.reg (static registration).
//
#ifndef __DSGUIDS_H
#define __DSGUIDS_H

// P0 probe sink filter (dsprobeflt.dll)
// {2a281527-9d33-4c1a-9d61-447efffca8c5}
DEFINE_GUID(CLSID_CeonpiDsProbe,
    0x2a281527, 0x9d33, 0x4c1a, 0x9d, 0x61, 0x44, 0x7e, 0xff, 0xfc, 0xa8, 0xc5);

// P1 VideoCore video decoder (vcvdec.dll)
// {982c0073-d9ee-42bd-b1b4-f70d8ab9187e}
DEFINE_GUID(CLSID_CeonpiVcVideoDecoder,
    0x982c0073, 0xd9ee, 0x42bd, 0xb1, 0xb4, 0xf7, 0x0d, 0x8a, 0xb9, 0x18, 0x7e);

// P3 AAC audio decoder (aacdec.dll, fdk-aac)
// {6f2d86e8-dc56-4555-9e05-35b62572af49}
DEFINE_GUID(CLSID_CeonpiAacDecoder,
    0x6f2d86e8, 0xdc56, 0x4555, 0x9e, 0x05, 0x35, 0xb6, 0x25, 0x72, 0xaf, 0x49);

// P4 DVD LPCM audio decoder (lpcmdec.dll)
// {20073c61-8837-4cc8-87dd-a9a12ffe5ffe}
DEFINE_GUID(CLSID_CeonpiLpcmDecoder,
    0x20073c61, 0x8837, 0x4cc8, 0x87, 0xdd, 0xa9, 0xa1, 0x2f, 0xfe, 0x5f, 0xfe);

// P2 VideoCore zero-copy overlay video renderer (vcvrend.dll)
// {4b7f2c1a-8e31-4a5d-9c24-6d1e8a5b3f72}
DEFINE_GUID(CLSID_CeonpiVcVideoRenderer,
    0x4b7f2c1a, 0x8e31, 0x4a5d, 0x9c, 0x24, 0x6d, 0x1e, 0x8a, 0x5b, 0x3f, 0x72);

// P2 private zero-copy video subtype between vcvdec.dll and vcvrend.dll
// {c3a1f840-5b2e-4d79-a612-8e4c9f0d2b51}
DEFINE_GUID(MEDIASUBTYPE_VC4_FRAME,
    0xc3a1f840, 0x5b2e, 0x4d79, 0xa6, 0x12, 0x8e, 0x4c, 0x9f, 0x0d, 0x2b, 0x51);

// P2 COM interface on vcvdec's zero-copy IMediaSample (vc4frame.h)
// {7e9d4b22-1c6a-4f83-b035-9a2d7c4e6f18}
DEFINE_GUID(IID_IVc4Frame,
    0x7e9d4b22, 0x1c6a, 0x4f83, 0xb0, 0x35, 0x9a, 0x2d, 0x7c, 0x4e, 0x6f, 0x18);

#endif
