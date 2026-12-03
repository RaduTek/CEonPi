#ifndef CEPLAYER_CENTERDLG_H
#define CEPLAYER_CENTERDLG_H

// Centres a window on its owner/parent (or on the work area when it has none)
// and keeps it inside the work area.
static inline void CenterWindowOnParent(HWND hWnd)
{
    RECT rcWnd, rcRef, rcWork;
    HWND hParent = GetParent(hWnd);
    int  w, h, x, y;

    if (NULL == hWnd || !GetWindowRect(hWnd, &rcWnd))
    {
        return;
    }

    if (!SystemParametersInfo(SPI_GETWORKAREA, 0, &rcWork, 0))
    {
        rcWork.left   = 0;
        rcWork.top    = 0;
        rcWork.right  = GetSystemMetrics(SM_CXSCREEN);
        rcWork.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    if (NULL == hParent || !IsWindowVisible(hParent) || !GetWindowRect(hParent, &rcRef))
    {
        rcRef = rcWork;
    }

    w = rcWnd.right - rcWnd.left;
    h = rcWnd.bottom - rcWnd.top;
    x = rcRef.left + ((rcRef.right - rcRef.left) - w) / 2;
    y = rcRef.top + ((rcRef.bottom - rcRef.top) - h) / 2;

    if (x + w > rcWork.right)  x = rcWork.right - w;
    if (y + h > rcWork.bottom) y = rcWork.bottom - h;
    if (x < rcWork.left) x = rcWork.left;
    if (y < rcWork.top)  y = rcWork.top;

    SetWindowPos(hWnd, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

#endif // CEPLAYER_CENTERDLG_H
