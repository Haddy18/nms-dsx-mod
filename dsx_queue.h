#ifndef NMS_DSX_QUEUE_H
#define NMS_DSX_QUEUE_H

/* Shared memory between the XINPUT9_1_0.dll proxy inside NMS.exe and
 * nms-dsx-helper.exe. DSX ignores effect packets sent from inside the game
 * process, so the proxy writes them here and the helper sends them to DSX. */

#define DSX_QUEUE_NAME "Local\\NmsDsxQueue"
#define DSXQ_MAGIC 0x4E4D5344u /* "NMSD" */
#define DSXQ_SLOTS 64
#define DSXQ_ENTRY 512

typedef struct {
    volatile LONG magic;     /* DSXQ_MAGIC, written once by the proxy */
    volatile LONG head;      /* written by the proxy */
    volatile LONG tail;      /* written by the helper */
    volatile LONG heartbeat; /* proxy alive stamp, GetTickCount */
    volatile LONG connected; /* last ping result, set by the helper */
    volatile LONG haptics;   /* 1 = pad has haptics, 0 = no, -1 = unknown */
    volatile LONG pid;       /* game process id, for exit detection */
    char entries[DSXQ_SLOTS][DSXQ_ENTRY];
} DsxQueue;

#endif
