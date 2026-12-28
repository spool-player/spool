#!/usr/bin/env bash
# A debuggable APK must never carry the release certificate: anybody with the
# file could then attach to an app that installs over the published one.
#
# usage: check-signers.sh BUILD_TOOLS_VERSION DIRECTORY [RELEASE_APK]
#
# RELEASE_APK must have the release certificate as its one signer and must not
# be debuggable. For debuggable APKs any mention of the certificate counts, a
# second signer or source stamp too: there a wide match refuses more, not less.
set -euo pipefail

RELEASE_CERTIFICATE=0c9deff0513eed6d43521df31ad6d2d8e928c029b146d902f4bcc25a883c1fb8
build_tools="$ANDROID_HOME/build-tools/$1" directory="$2" release="${3:-}"

for apk in ${release:+"$release"} "$directory"/*.apk; do
  signers="$("$build_tools/apksigner" verify --print-certs "$apk" | grep -F 'certificate SHA-256 digest: ')"
  badging="$("$build_tools/aapt" dump badging "$apk")"
  released=no debuggable=no
  if grep -Fq "$RELEASE_CERTIFICATE" <<<"$signers"; then released=yes; fi
  if grep -Fxq application-debuggable <<<"$badging"; then debuggable=yes; fi
  printf '%s: release certificate %s, debuggable %s\n' "${apk##*/}" "$released" "$debuggable"
  if [[ "$released$debuggable" == yesyes ]] || [[ "$apk" == "$release" &&
    "$(grep '^Signer ' <<<"$signers")" != "Signer #1 certificate SHA-256 digest: $RELEASE_CERTIFICATE" ]]; then
    echo "error: $apk has the wrong signer" >&2
    exit 1
  fi
done
