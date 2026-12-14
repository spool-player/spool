// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Declarations of what Spool names and nothing
// else; the real build compiles against the SDK's own header.
#pragma once
#include <stdbool.h>
typedef struct _LSHandle LSHandle;
typedef struct _LSMessage LSMessage;
typedef bool (*LSFilterFunc)(LSHandle *handle, LSMessage *message, void *user_data);
const char *LSMessageGetPayload(LSMessage *message);
