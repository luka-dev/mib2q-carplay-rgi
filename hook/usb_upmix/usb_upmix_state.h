/*
 * usb_upmix_state.h -- what the start check (usb_upmix_start.c) and the upmix
 * (usb_upmix.c) tell each other about this boot, over restarts of media.
 *
 * STATE_FILE lives in /tmp, so it is gone after a power cycle: "<phase> <launches>".
 *   s  media was started with the library, nothing heard from it yet
 *   i  the library answered and no stream is being upmixed
 *   a  a stream is being upmixed
 * media coming back while the phase is s or a means it may have died with us
 * inside: the rest of this boot is stock, and STRIKE_FILE gets one more byte.
 * With USB_UPMIX_MAX_STRIKES bytes the library stays off until the next install.
 */
#ifndef USB_UPMIX_STATE_H
#define USB_UPMIX_STATE_H

#ifndef USB_UPMIX_STATE_FILE
#define USB_UPMIX_STATE_FILE  "/tmp/carplay_usb_upmix.state"
#endif
#ifndef USB_UPMIX_STRIKE_FILE
#define USB_UPMIX_STRIKE_FILE "/mnt/persist/carplay/usb_upmix_strikes"
#endif
#ifndef USB_UPMIX_LOG_FILE
#define USB_UPMIX_LOG_FILE    "/tmp/carplay_usb_upmix.log"
#endif
/* Why the last stock start was one.  Not in /tmp, which may be the reason. */
#ifndef USB_UPMIX_WHY_FILE
#define USB_UPMIX_WHY_FILE    "/mnt/persist/carplay/usb_upmix_stock_start"
#endif
#define USB_UPMIX_MAX_STRIKES 3
#define USB_UPMIX_MAX_LAUNCHES 3

extern int usb_upmix_stock;

#endif
