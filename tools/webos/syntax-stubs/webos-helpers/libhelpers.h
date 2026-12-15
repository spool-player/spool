// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Every declaration is copied from the SDK's
// header and the webOS build holds it to that header
// (tools/webos/check-syntax-stubs.py); a function the SDK defines inline is
// declared without its body. Only what Spool names is here.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LSHandle LSHandle;
typedef struct LSMessage LSMessage;
typedef unsigned long LSMessageToken;

typedef bool (*LSFilterFunc)(LSHandle *sh, LSMessage *reply, void *ctx);

typedef struct HContext {
    LSFilterFunc callback;
    void *userdata;
    void *unknown;
    int multiple;
    int pub;
    LSMessageToken ret_token;
} HContext;

// Both return 0 on success.
int HLunaServiceCall(const char *uri, const char *payload, HContext *context);
int HUnregisterServiceCallback(HContext *context);

#ifdef __cplusplus
}
#endif
