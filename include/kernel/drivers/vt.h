#pragma once

#include <stdint.h>

/* <linux/vt.h> ioctls */
#define VT_OPENQRY      0x5600  /* Find available vt */
#define VT_GETMODE      0x5601  /* Get mode of active vt */
#define VT_SETMODE      0x5602  /* Set mode of active vt */
#define VT_GETSTATE     0x5603  /* Get global vt state info */
#define VT_SENDSIG      0x5604  /* Signal to send to bitmask of vts */
#define VT_RELDISP      0x5605  /* Release display */
#define VT_ACTIVATE     0x5606  /* Make vt active */
#define VT_WAITACTIVE   0x5607  /* Wait for vt active */
#define VT_DISALLOCATE  0x5608  /* Free memory associated to vt */

#define VT_AUTO         0x00    /* Auto vt switching */
#define VT_PROCESS      0x01    /* Process controls switching */
#define VT_ACKACQ       0x02    /* Acknowledge switch */

struct vt_mode {
    char mode;      /* VT_AUTO or VT_PROCESS */
    char waitv;     /* If set, hang on writes if not active */
    short relsig;   /* Signal to raise on release req */
    short acqsig;   /* Signal to raise on acquisition */
    short frsig;    /* Unused (set to 0) */
};

struct vt_stat {
    uint16_t v_active;
    uint16_t v_signal;
    uint16_t v_state;
};

#define KDSETMODE       0x4B3A  /* Set text/graphics mode */
#define KDGETMODE       0x4B3B  /* Get current mode */
#define KD_TEXT         0x00
#define KD_GRAPHICS     0x01

#define KDGKBMODE       0x4B44  /* Get current keyboard mode */
#define KDSKBMODE       0x4B45  /* Set current keyboard mode */
#define K_RAW           0x00
#define K_XLATE         0x01
#define K_MEDIUMRAW     0x02
#define K_UNICODE       0x03

#define KDGKBTYPE       0x4B33  /* Get keyboard type */
#define KB_101          0x02