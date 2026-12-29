Fraunhofer FDK AAC Codec Library - decoder subset (CEonPi)

Source: https://github.com/mstorsjo/fdk-aac, commit ec82feb39662ac77e24ee9b324d5962e91bc79c5 2026-11-13
(version 3.0.0 per its ChangeLog). Licence: NOTICE in this folder (Fraunhofer FDK
AAC Codec licence: redistribution allowed with the complete licence text and the
complete source code; NO patent licence is granted - AAC decoding may need a
patent licence, e.g. from Via Licensing, depending on the use).

What was taken: the decoder libraries libAACdec, libArithCoding, libDRCdec, libFDK,
libMpegTPDec, libPCMutils, libSACdec, libSBRdec and libSYS (include and src),
without the mips, ppc and x86 architecture folders. The encoder libraries,
xHE-AAC and the command line tools are not included.

Changes: NONE to the code. Files were copied byte for byte except that line
endings were converted to CRLF (the Windows CE build tools need them). The
licence headers keep their two non-ASCII characters (copyright sign, o-umlaut,
UTF-8) unchanged, as the licence text must be retained complete; they sit in
comments and are harmless to the compiler. This is a deliberate exception to
the BSP rule "plain ASCII source files".

Build files added by CEonPi (not part of fdk-aac): dirs, lib*/dirs,
lib*/src/sources and lib*/src/makefile. Each library builds as a static
library fdk_<name>.lib (source lists from fdk-aac's Makefile.am), linked into
aacdec.dll (src\dshow\aacdec).

Compiler notes (VS2008, ARM): Windows CE's build passes -D_M_ARM, so
FDK_archdef.h defines __arm__ and includes armintr.h; all ARM inline
assembler in lib*/include/arm is guarded by __GNUC__, so the generic C++
code is compiled. _M_ARM is not 5, so the ARM "16x16 multiply" variant of the
fixed-point tables is used.
