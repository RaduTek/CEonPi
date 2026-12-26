OpenGL ES client for the VideoCore IV
=====================================

interface\khronos, interface\peer and helpers\v3d are Broadcom's client library from
Raspberry Pi userland (https://github.com/raspberrypi/userland), commit
a54a0dbb2b8dcf9bafdddfc9a9374fb51d97e976, under the BSD licence in
LICENCE.txt. The Khronos headers in interface\khronos\include have their own
notices. The OpenGL ES implementation itself runs in the firmware (start.elf);
this code sends it the calls.

Not taken: OpenVG, OpenWF, the Linux layers, the Android and Nvidia headers.

Changes to the upstream files (converted to CRLF):
  egl_client.c, egl_client_cr.c,        quotation marks in comments to ASCII
  egl_client_config_cr.c
  khrn_int_util.h                       _msb with a compiler intrinsic
  khrn_client_rpc.h, glxx_client.c      casts needed by a C++ compiler
  khrn_client.h, khrn_client.c,         glGetError asks the firmware only when
  khrn_client_rpc.h, glxx_client.c      needed (rpc_error_possible, ce_rpc.cpp)
  khrn_client_platform.h                OpenWF part disabled
  khrn_client_platform_filler_vcos_vchiq.h   one missing prototype
  khrn_options.c                        no getenv on Windows CE
  egl_client_context.c                  OpenVG parts under NO_OPENVG
  egl_khr_image_client.c                no libvcsm
  EGL\eglext.h                          no Android and Nvidia headers

CEonPi's own files: interface\vcos and interface\vmcs_host (small stand-ins
for the headers of that name), libEGL, libGLESv2, glestest,
glesbench, slbench, glxgears (from es2gears, licence in glxgears.cpp).
