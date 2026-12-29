Unicode true

!include "MUI2.nsh"
!include "${SOURCE_ROOT}\tools\windows\package-files.nsh"

!ifndef VERSION
    !error "VERSION is required"
!endif
!ifndef STAGE_DIR
    !error "STAGE_DIR is required"
!endif
!ifndef SOURCE_ROOT
    !error "SOURCE_ROOT is required"
!endif
!ifndef OUTPUT_FILE
    !error "OUTPUT_FILE is required"
!endif

Name "Spool"
OutFile "${OUTPUT_FILE}"
Icon "${SOURCE_ROOT}\app\icons\spool.ico"
UninstallIcon "${SOURCE_ROOT}\app\icons\spool.ico"
InstallDir "$LocalAppData\Programs\Spool"
InstallDirRegKey HKCU "Software\Spool" "InstallDir"
RequestExecutionLevel user
ManifestDPIAware true
SetCompressor /SOLID lzma
ShowInstDetails nevershow
ShowUninstDetails nevershow
BrandingText "Spool"

VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "Spool"
VIAddVersionKey /LANG=1033 "FileDescription" "Spool installer"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "Spool contributors"

!define MUI_ABORTWARNING
!define MUI_ICON "${SOURCE_ROOT}\app\icons\spool.ico"
!define MUI_UNICON "${SOURCE_ROOT}\app\icons\spool.ico"
!define MUI_FINISHPAGE_RUN "$InstDir\spool.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Launch Spool"

!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

; Puts Spool in Explorer's "Open with" list. It never becomes the default.
!define OPEN_WITH_KEY "Software\Classes\Applications\spool.exe"
!macro OpenWith EXTENSION
    WriteRegStr HKCU "${OPEN_WITH_KEY}\SupportedTypes" "${EXTENSION}" ""
!macroend

; Probe this installation, including releases that predate this check.
; Request write access (denied for an executing image), but share read,
; write and delete so a cooperative scanner does not look like Spool.
!macro RequireClosed
check:
    IfFileExists "$InstDir\spool.exe" 0 ready
    System::Call 'kernel32::CreateFileW(w "$InstDir\spool.exe", i 0x40000000, i 7, p 0, i 3, i 0, p 0) p.r0'
    StrCmp $0 -1 busy
    System::Call 'kernel32::CloseHandle(p r0)'
    Goto ready
busy:
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "Spool is in use. Close Spool, then choose Retry." /SD IDCANCEL IDRETRY check
    SetErrorLevel 32
    Quit
ready:
!macroend

Section "Spool" SEC_APP
    SectionIn RO
    !insertmacro RequireClosed
    SetShellVarContext current
    SetOutPath "$InstDir"
    !insertmacro RemovePackage update
    File /oname=.spool-files "${FILE_LIST}"
    File /r "${STAGE_DIR}\*"

    WriteUninstaller "$InstDir\Uninstall.exe"
    CreateDirectory "$SMPROGRAMS\Spool"
    CreateShortcut "$SMPROGRAMS\Spool\Spool.lnk" "$InstDir\spool.exe"
    CreateShortcut "$SMPROGRAMS\Spool\Uninstall Spool.lnk" "$InstDir\Uninstall.exe"

    WriteRegStr HKCU "Software\Spool" "InstallDir" "$InstDir"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "DisplayName" "Spool"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "DisplayVersion" "${VERSION}"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "DisplayIcon" "$InstDir\spool.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "InstallLocation" "$InstDir"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "UninstallString" '"$InstDir\Uninstall.exe"'
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "NoModify" 1
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool" \
        "NoRepair" 1

    WriteRegStr HKCU "${OPEN_WITH_KEY}" "FriendlyAppName" "Spool"
    WriteRegStr HKCU "${OPEN_WITH_KEY}\shell\open\command" "" '"$InstDir\spool.exe" "%1"'
    !insertmacro OpenWith ".mkv"
    !insertmacro OpenWith ".mp4"
    !insertmacro OpenWith ".m4v"
    !insertmacro OpenWith ".mov"
    !insertmacro OpenWith ".webm"
    !insertmacro OpenWith ".avi"
    !insertmacro OpenWith ".wmv"
    !insertmacro OpenWith ".mpg"
    !insertmacro OpenWith ".mpeg"
    !insertmacro OpenWith ".ts"
    !insertmacro OpenWith ".m2ts"
    !insertmacro OpenWith ".flv"
    !insertmacro OpenWith ".ogv"
    !insertmacro OpenWith ".3gp"
    !insertmacro OpenWith ".mp3"
    !insertmacro OpenWith ".m4a"
    !insertmacro OpenWith ".aac"
    !insertmacro OpenWith ".flac"
    !insertmacro OpenWith ".ogg"
    !insertmacro OpenWith ".opus"
    !insertmacro OpenWith ".wav"
    !insertmacro OpenWith ".wma"
    !insertmacro OpenWith ".mka"
    ; SHCNE_ASSOCCHANGED: Explorer reads the list again.
    System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section "Uninstall"
    !insertmacro RequireClosed
    SetShellVarContext current
    Delete "$SMPROGRAMS\Spool\Spool.lnk"
    Delete "$SMPROGRAMS\Spool\Uninstall Spool.lnk"
    RMDir "$SMPROGRAMS\Spool"

    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool"
    DeleteRegKey HKCU "Software\Spool"
    DeleteRegKey HKCU "${OPEN_WITH_KEY}"
    System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'

    !insertmacro RemovePackage uninstall
    Delete "$InstDir\Uninstall.exe"
    RMDir "$InstDir"
SectionEnd
