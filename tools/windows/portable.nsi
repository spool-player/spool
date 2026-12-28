Unicode true

!ifndef VERSION
    !error "VERSION is required"
!endif
!ifndef STAGE_DIR
    !error "STAGE_DIR is required"
!endif
!ifndef PAYLOAD_ID
    !error "PAYLOAD_ID is required"
!endif
!ifndef SOURCE_ROOT
    !error "SOURCE_ROOT is required"
!endif
!ifndef OUTPUT_FILE
    !error "OUTPUT_FILE is required"
!endif

Name "Spool Portable"
OutFile "${OUTPUT_FILE}"
Icon "${SOURCE_ROOT}\app\icons\spool.ico"
RequestExecutionLevel user
SilentInstall silent
AutoCloseWindow true
ManifestDPIAware true
SetCompressor /SOLID lzma
!define PAYLOAD_DIR "$LocalAppData\spool-jellyfin\portable\${VERSION}-${PAYLOAD_ID}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "Spool Portable"
VIAddVersionKey /LANG=1033 "FileDescription" "Spool portable launcher"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "Spool contributors"

Section
    ; /D belongs to NSIS. It must not redirect the portable cache.
    StrCpy $InstDir "${PAYLOAD_DIR}"
    System::Call 'kernel32::GetCurrentDirectoryW(i ${NSIS_MAX_STRLEN}, w .r9)'
    IfFileExists "$InstDir\.payload-complete" launch

    SetOutPath "$InstDir"
    File /r "${STAGE_DIR}\*"

    FileOpen $0 "$InstDir\.payload-complete" w
    FileWrite $0 "${PAYLOAD_ID}"
    FileClose $0

launch:
    ; Keep the original quoting and Unicode, even when a selection is longer
    ; than an NSIS string. Remove only NSIS switches at argument boundaries.
    System::Call 'kernel32::GetCommandLineW() p.r0'
    System::Call 'shlwapi::PathGetArgsW(p r0) p.r0'
    System::Call 'shlwapi::StrDupW(p r0) p.r0'
    StrCpy $1 $0
argument:
    System::Call 'kernel32::lstrcpynW(w .r2, p r1, i 8)'
    StrCmp $2 "" start
    StrCpy $3 "$2 " 3
    StrCmpS $3 "/D=" end_args
    StrCmpS $3 "/S " skip
    StrCpy $3 "$2 " 6
    StrCmpS $3 "/NCRC " skip
    System::Call 'shlwapi::PathGetArgsW(p r1) p.r1'
    Goto argument
skip:
    System::Call 'shlwapi::PathGetArgsW(p r1) p.r3'
    System::Call 'kernel32::lstrlenW(p r3) i.r4'
    IntOp $4 $4 + 1
    IntOp $4 $4 * 2
    System::Call 'kernel32::RtlMoveMemory(p r1, p r3, i r4)'
    Goto argument
end_args:
    System::Call '*$1(&i2 0)'
start:
    System::Call 'shell32::ShellExecuteW(p 0, w "open", w "$InstDir\spool.exe", p r0, w r9, i 1) p.r1'
    System::Call 'kernel32::LocalFree(p r0)'
    IntCmp $1 32 launch_failed launch_failed
    Call PruneOldPayloads
    Goto done

launch_failed:
    MessageBox MB_ICONSTOP "Spool could not be launched."
    SetErrorLevel 1

done:
SectionEnd

Function PruneOldPayloads
    ; The application is already running. Keep this silent launcher alive in
    ; the background briefly, then remove every obsolete extracted payload.
    Sleep 10000
    FindFirst $0 $1 "$LocalAppData\spool-jellyfin\portable\*"

prune_loop:
    StrCmp $1 "" prune_done
    StrCmp $1 "." prune_next
    StrCmp $1 ".." prune_next
    StrCmp $1 "${VERSION}-${PAYLOAD_ID}" prune_next
    RMDir /r "$LocalAppData\spool-jellyfin\portable\$1"

prune_next:
    FindNext $0 $1
    Goto prune_loop

prune_done:
    FindClose $0
FunctionEnd
