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

#endif
