//
// raspi_rotate.h - touch coordinates on a display turned in config.txt
//
// The firmware turns the picture, the touch sensor does not turn with it.
// Kernel mode drivers only. See docs\display.md, "Rotation".
//

#ifndef _RASPI_ROTATE_H_
#define _RASPI_ROTATE_H_

#include "raspi_ioctl.h"

// All zero (not turned) if the OAL does not know the IOCTL.
static __inline void RaspiGetDisplayRotation(RASPI_DISPLAY_ROTATION *pRot)
{
    DWORD cb = 0;

    if (!KernelIoControl(IOCTL_HAL_MY_GET_DISPLAY_ROTATION, NULL, 0, pRot, sizeof(*pRot), &cb) ||
        (cb != sizeof(*pRot)))
        memset(pRot, 0, sizeof(*pRot));
}

// Position on the sensor -> position in the picture turned clockwise by
// dwRotation * 90 degrees. x of cx and y of cy, 0 <= x < cx; the ranges are
// swapped with the axes.
static __inline void RaspiRotatePoint(DWORD dwRotation, DWORD *px, DWORD *pcx, DWORD *py, DWORD *pcy)
{
    DWORD t;

    dwRotation &= 3;
    if (dwRotation & 1) {
        t = *px; *px = *py; *py = t;
        t = *pcx; *pcx = *pcy; *pcy = t;
    }
    if (dwRotation >= 2)                            // 180, 270
        *px = *pcx - 1 - *px;
    if ((dwRotation == 1) || (dwRotation == 2))     // 90, 180
        *py = *pcy - 1 - *py;
}

#endif // _RASPI_ROTATE_H_
