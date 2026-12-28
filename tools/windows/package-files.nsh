!include "FileFunc.nsh"

; Setup and Uninstall both consume the list from the installed version.
; Without one (including 0.12.0) never guess which other files are ours.
!macro RemovePackage MODE
    ClearErrors
    FileOpen $0 "$InstDir\.spool-files" r
    IfErrors done
next:
    ClearErrors
    FileReadUTF16LE $0 $1
    IfErrors close
    StrCpy $2 $1 1 -1
    StrCmp $2 "$\n" 0 close
    StrCpy $1 $1 -1
    StrCpy $2 $1 1 -1
    StrCmp $2 "$\r" 0 +2
    StrCpy $1 $1 -1
!if "${MODE}" == "update"
    ; File overwrites spool.exe with read sharing. Deleting it first
    ; would reserve its name until the last scanner handle closes.
    ; Still unlink a replaced symlink instead of writing through it.
    StrCmp $1 "spool.exe" 0 checkPath
    System::Call 'kernel32::GetFileAttributesW(w "$InstDir\spool.exe") i.r3'
    IntOp $3 $3 & 0x400
    StrCmp $3 0 next
checkPath:
!endif
    ; Reject traversal and never follow a directory replaced by a junction.
    StrCpy $1 "$InstDir\$1"
    GetFullPathName $2 "$1"
    StrCmp $1 $2 0 next
checkParent:
    ${GetParent} "$2" $2
    StrCmp $2 "$InstDir" remove
    StrCmp $2 "" next
    System::Call 'kernel32::GetFileAttributesW(w r2) i.r3'
    IntOp $3 $3 & 0x400
    IntCmp $3 0 checkParent next next
remove:
    ; DeleteFileW treats the name literally. Stop at the first nonempty folder.
    System::Call 'kernel32::DeleteFileW(w r1)'
removeParent:
    ${GetParent} "$1" $1
    StrCmp $1 "$InstDir" next
    System::Call 'kernel32::RemoveDirectoryW(w r1) i.r3'
    StrCmp $3 0 next removeParent
close:
    FileClose $0
    Delete "$InstDir\.spool-files"
done:
!macroend
