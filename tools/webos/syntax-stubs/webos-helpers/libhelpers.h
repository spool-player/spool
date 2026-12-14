// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Declarations of what Spool names and nothing
// else; the real build compiles against the SDK's own header.
#pragma once
#include <luna-service2/lunaservice.h>
#include <stdbool.h>
typedef struct HContext {
    bool pub;
    bool multiple;
    LSFilterFunc callback;
    void *userdata;
} HContext;
int HLunaServiceCall(const char *uri, const char *payload, HContext *context);
bool HUnregisterServiceCallback(HContext *context);
