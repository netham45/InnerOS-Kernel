#ifndef FREEBSD_DISPLAY_RFB_H
#define FREEBSD_DISPLAY_RFB_H

/* Native controller command: FRAME_READ plus the Linux desktop guest's
 * CONSOLE input channel. No in-process Linux task or scanout pointer. */
int lklctl_rfb(int ctl_number, int argc, char **argv);

#endif
