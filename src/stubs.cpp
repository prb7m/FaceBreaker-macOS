#include <rex/hook.h>
static u32 StubFail() { return 0x80070005; }
REX_HOOK(__imp__XUsbcamCreate, StubFail)
REX_HOOK(__imp__XUsbcamDestroy, StubFail)
REX_HOOK(__imp__XUsbcamGetState, StubFail)
REX_HOOK(__imp__XUsbcamReadFrame, StubFail)
REX_HOOK(__imp__XUsbcamSetCaptureMode, StubFail)
REX_HOOK(__imp__XUsbcamSetConfig, StubFail)
REX_HOOK(__imp__XUsbcamSetView, StubFail)
