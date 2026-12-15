// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Every declaration is copied from the SDK's
// header and the webOS build holds it to that header
// (tools/webos/check-syntax-stubs.py); a function the SDK defines inline is
// declared without its body. Only what Spool names is here.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned long LSMessageToken;
typedef struct LSHandle LSHandle;
typedef struct LSMessage LSMessage;

const char *LSMessageGetPayload(LSMessage *message);

typedef bool (*LSFilterFunc)(LSHandle *sh, LSMessage *reply, void *ctx);

#ifdef __cplusplus
}
#endif
