/* R4 native: libpad. The game's two receive buffers (PadInitDirect) are filled every field from the host's pads:
   a digital pad in port 1 for now, nothing in port 2. */
#include "hle.h"

static uint32_t buffers[2];
static int started;

void pad_field(void)
{
    if (!started) {
        return;
    }
    for (int port = 0; port < 2; port++) {
        uint32_t b = buffers[port];
        if (!b) {
            continue;
        }
        if (port == 1) {
            SB(b, 0xFF);   /* no controller */
            continue;
        }
        uint16_t pressed = host_pad_buttons(port);
        SB(b + 0, 0x00);
        SB(b + 1, 0x41);
        SB(b + 2, (uint8_t)~pressed);
        SB(b + 3, (uint8_t)(~pressed >> 8));
    }
}

void hle_PadInitDirect(void)
{
    buffers[0] = A0;
    buffers[1] = A1;
    RET(1);
}

void hle_PadStartCom(void) { started = 1; pad_field(); RET(1); }
void hle_PadStopCom(void) { started = 0; RET(1); }
void hle_PadGetState(void) { RET((A0 & 0xF0) ? 0 : 6); }   /* port 1 stable, port 2 disconnected */
void hle_PadInfoMode(void) { RET((A1 == 1) ? 4 : 0); }     /* current id: digital */
void hle_PadInfoAct(void) { RET(0); }
void hle_PadInfoComb(void) { RET(0); }
void hle_PadSetActAlign(void) { RET(1); }
void hle_PadSetMainMode(void) { RET(1); }
void hle_PadSetAct(void) { RET(1); }
void hle_PadChkVsync(void) { RET(1); }
void hle_PadChkMtap(void) { RET(0); }

/* libcomb (the link cable on the serial port): no cable */
void hle_AddCOMB(void) { RET(1); }
void hle_DelCOMB(void) { RET(1); }
void hle_ChangeClearSIO(void) { RET(0); }
void hle_comb_control(void) { RET(0); }

/* libmcx (the PocketStation), unnamed by the signatures: the card in slot 1 is a plain memory card, so a PocketStation
   command started (0x8009D8DC) completes (McxSync, 0x8009C170) with McxErrInvalid (2), as a memory card answers. */
static uint32_t mcxCommand = 12;
void hle_mcx_start(void) { RET(1); }
void hle_mcx_sync(void)
{
    if (A1) SW(A1, mcxCommand);
    if (A2) SW(A2, 2);
    RET(1);
}
