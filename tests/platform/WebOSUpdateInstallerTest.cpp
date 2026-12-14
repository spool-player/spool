#include "platform/webos/WebOSUpdateInstaller.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <cstdlib>

using namespace Spool;

namespace {
using SpoolTests::require;
using Kind = WebOSUpdateInstaller::Reply::Kind;

WebOSUpdateInstaller::Reply reply(const char *line)
{
    return WebOSUpdateInstaller::parseResponse(line);
}
}

SPOOL_TEST_MAIN("webos-update-installer")
{
    require(reply(R"({"returnValue":true,"statusValue":30,"details":{"packageId":"com.sachk.spool"}})").kind
            == Kind::Installed,
        "status 30 for Spool's own package completes the installation");
    require(reply(R"({"returnValue":true,"statusValue":30,"details":{"packageId":"com.example.other"}})").kind
            == Kind::Failed,
        "status 30 for another package is not this installation succeeding");
    require(
        reply(R"({"returnValue":true,"statusValue":30,"details":{"packageId":"com.sachk.spool","errorCode":-9}})").kind
            == Kind::Failed,
        "an error in the reply outranks its completion status");

    const auto refused = reply(R"({"returnValue":false,"errorCode":7,"errorText":"Denied"})");
    require(refused.kind == Kind::Failed && refused.text == QLatin1String("7: Denied"),
        "a refusal ends the installation with webOS's code and text");
    const auto failed = reply(R"({"returnValue":true,"details":{"errorCode":"-5","reason":"FAILED_IPKG_INSTALL"}})");
    require(failed.kind == Kind::Failed && failed.text == QLatin1String("-5: FAILED_IPKG_INSTALL"),
        "an installer error ends the installation with its reason");
    require(reply("luna-send: timed out").kind == Kind::Failed, "a line that is not JSON ends the installation");

    const auto progress = reply(R"({"returnValue":true,"statusValue":22,"details":{"statusText":"installing"}})");
    require(progress.kind == Kind::Progress && progress.text == QLatin1String("installing"),
        "an intermediate status is progress, in webOS's own words");
    require(reply(R"({"returnValue":true})").kind == Kind::Progress,
        "a subscription acknowledgement does not end the installation");
    require(reply(" \n").kind == Kind::None, "blank lines between replies are skipped");
    return EXIT_SUCCESS;
}
