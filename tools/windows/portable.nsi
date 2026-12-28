Unicode true

!include "${SOURCE_ROOT}\tools\windows\package-files.nsh"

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
    ; Serialize launch and pruning, including simultaneous Explorer opens.
    System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Local\SpoolPortableLaunch") p.r8'
    System::Call 'kernel32::WaitForSingleObject(p r8, i 60000) i.r7'
    StrCmp $7 0 locked
    StrCmp $7 128 locked launch_failed
locked:
    ; /D belongs to NSIS. It must not redirect the portable cache.
    StrCpy $InstDir "${PAYLOAD_DIR}"
    System::Call 'kernel32::GetCurrentDirectoryW(i ${NSIS_MAX_STRLEN}, w .r9)'
    IfFileExists "$InstDir\.payload-complete" launch

    SetOutPath "$InstDir"
    File /oname=.spool-files "${FILE_LIST}"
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
    System::Call 'kernel32::ReleaseMutex(p r8)'
    System::Call 'kernel32::CloseHandle(p r8)'
SectionEnd

; RMDir /r can follow junctions inside the payload. Abort the walk
; before it descends into any reparse point.
Function CheckLegacyEntry
    System::Call 'kernel32::GetFileAttributesW(w R9) i.r0'
    IntOp $0 $0 & 0x400
    StrCmp $0 0 +2
    SetErrors
    Push ""
FunctionEnd

; Through 0.12.0 the launcher wrote the 16 lowercase hex digits of the
; payload ID, without a newline, and had no file list. Round-trip the
; entire folder name so partial or noncanonical versions never match.
Function PruneLegacyPayload
    System::Call 'msvcrt::swscanf(w r6, w "0.%2u.%5u-%16[0-9a-f]", *i .r1, *i .r2, w .r3) i.r0 ?c'
    StrCmp $0 3 0 done
    StrCmpS $6 "0.$1.$2-$3" 0 done
    StrLen $0 $3
    StrCmp $0 16 0 done
    IntCmpU $1 12 0 older done
    StrCmp $2 0 0 done
older:
    IntCmpU $2 65535 0 0 done
    ClearErrors
    FileOpen $0 "$InstDir\.payload-complete" r
    IfErrors done
    FileSeek $0 0 END $1
    FileSeek $0 0 SET
    FileRead $0 $2 16
    FileClose $0
    IfErrors done
    StrCmp $1 16 0 done
    StrCmpS $2 $3 0 done
    ${Locate} "$InstDir" "/L=FD" CheckLegacyEntry
    IfErrors done
    System::Call 'kernel32::DeleteFileW(w "$InstDir\spool.exe") i.r7'
    StrCmp $7 0 done
    RMDir /r "$InstDir"
done:
FunctionEnd

Function PruneOldPayloads
    FindFirst $5 $6 "$LocalAppData\spool-jellyfin\portable\*"

prune_loop:
    StrCmp $6 "" prune_done
    StrCmp $6 "." prune_next
    StrCmp $6 ".." prune_next
    StrCmp $6 "${VERSION}-${PAYLOAD_ID}" prune_next
    StrCpy $InstDir "$LocalAppData\spool-jellyfin\portable\$6"
    System::Call 'kernel32::GetFileAttributesW(w "$InstDir") i.r7'
    IntOp $7 $7 & 0x410 ; directory, excluding reparse points
    IntCmp $7 0x10 0 prune_next prune_next
    IfFileExists "$InstDir\.payload-complete" 0 prune_next
    System::Call 'kernel32::GetFileAttributesW(w "$InstDir\.spool-files") i.r7 ?e'
    Pop $0
    StrCmp $7 -1 0 listed
    StrCmp $0 2 0 prune_next ; ERROR_FILE_NOT_FOUND, not access denied
    Call PruneLegacyPayload
    Goto prune_next
listed:
    ; Windows refuses to delete a running image. Claim it first, so a
    ; failed attempt leaves even the files not yet loaded untouched.
    System::Call 'kernel32::DeleteFileW(w "$InstDir\spool.exe") i.r7'
    StrCmp $7 0 prune_next
    Delete "$InstDir\.payload-complete"
    !insertmacro RemovePackage prune
    RMDir "$InstDir"

prune_next:
    FindNext $5 $6
    Goto prune_loop

prune_done:
    FindClose $5
FunctionEnd
