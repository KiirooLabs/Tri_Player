Unicode true

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "nsDialogs.nsh"
!include "WinMessages.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"
!insertmacro GetParameters
!insertmacro GetOptions
!include "_generated-build.nsh"

Name "Tri_Player ${APP_VERSION}"
Caption "Tri_Player Setup"
OutFile "${SETUP_OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\Tri_Player"
RequestExecutionLevel user
SetCompressor /SOLID zlib
CRCCheck force
ShowInstDetails show
ShowUninstDetails show
BrandingText "KiirooLabs"
Icon "${PROJECT_ROOT}\src\ui\res\TRI.ico"
UninstallIcon "${PROJECT_ROOT}\src\ui\res\TRI.ico"

VIProductVersion "${APP_FILE_VERSION}"
VIAddVersionKey /LANG=1033 "ProductName" "Tri_Player"
VIAddVersionKey /LANG=1033 "ProductVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=1033 "FileVersion" "${APP_FILE_VERSION}"
VIAddVersionKey /LANG=1033 "CompanyName" "KiirooLabs"
VIAddVersionKey /LANG=1033 "FileDescription" "Tri_Player Windows Installer"
VIAddVersionKey /LANG=1033 "LegalCopyright" "Copyright KiirooLabs"

!define MUI_ABORTWARNING
!define MUI_ICON "${PROJECT_ROOT}\src\ui\res\TRI.ico"
!define MUI_UNICON "${PROJECT_ROOT}\src\ui\res\TRI.ico"
!define MUI_FINISHPAGE_RUN "$INSTDIR\Tri_Player.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Launch Tri_Player"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${PROJECT_ROOT}\LICENSE"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_WELCOME
!insertmacro MUI_UNPAGE_CONFIRM
UninstPage custom un.DataPageCreate un.DataPageLeave
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

!insertmacro MUI_LANGUAGE "English"

Var UnDataCheckbox
Var UnDataState
Var ExistingInstallDirectory
Var UpdateHandoff

Function .onInit
    StrCpy $UpdateHandoff 0
    ${GetParameters} $R0
    ClearErrors
    ${GetOptions} $R0 "/TRIPLAYERUPDATE" $R1
    ${IfNot} ${Errors}
        StrCpy $UpdateHandoff 1
    ${EndIf}
    ClearErrors
    ${IfNot} ${RunningX64}
        MessageBox MB_ICONSTOP "This installer requires 64-bit Windows."
        Abort
    ${EndIf}
    SetShellVarContext current
    SetRegView 64
    ReadRegStr $ExistingInstallDirectory HKCU "Software\KiirooLabs\Tri_Player" "InstallDir"
    StrCmp $ExistingInstallDirectory "" init_done
    StrCpy $INSTDIR $ExistingInstallDirectory
init_done:
FunctionEnd

Function CheckInstallLocation
    StrCmp $ExistingInstallDirectory "" location_ok
    StrCmp $INSTDIR $ExistingInstallDirectory location_ok
    MessageBox MB_ICONSTOP "An existing Tri_Player installation is registered at $ExistingInstallDirectory. Use that directory to upgrade. To move Tri_Player, uninstall the existing copy first; user data will be preserved by default."
    Abort "The selected installation directory differs from the existing installation."
location_ok:
FunctionEnd

Function CheckTriPlayerClosed
    ${If} $UpdateHandoff == 1
        DetailPrint "Waiting for Tri_Player to finish shutting down..."
        StrCpy $R1 0
update_handoff_wait:
        nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\setup-payload.ps1" -CheckRunning'
        Pop $R0
        ${If} $R0 == 20
            IntOp $R1 $R1 + 1
            ${If} $R1 >= 120
                MessageBox MB_ICONSTOP "Tri_Player did not close within 60 seconds. Close it manually and run the installer again."
                Abort "The application did not exit before the update installer timeout."
            ${EndIf}
            Sleep 500
            Goto update_handoff_wait
        ${ElseIf} $R0 != 0
            Abort "Could not verify whether Tri_Player is running. Restart setup and try again."
        ${EndIf}
        Return
    ${EndIf}

check_again:
    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\setup-payload.ps1" -CheckRunning'
    Pop $R0
    ${If} $R0 == 20
        MessageBox MB_ICONEXCLAMATION|MB_RETRYCANCEL "Tri_Player is currently running. Close it before continuing with installation." IDRETRY check_again
        Abort "Installation cancelled because Tri_Player is running."
    ${ElseIf} $R0 != 0
        Abort "Could not verify whether Tri_Player is running. Restart setup and try again."
    ${EndIf}
FunctionEnd

Function InstallVCRuntimeIfNeeded
    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\setup-payload.ps1" -CheckVCRuntime -MinimumVCRuntimeVersion "${VC_MIN_VERSION}"'
    Pop $R0
    ${If} $R0 == 21
        MessageBox MB_ICONQUESTION|MB_YESNO|MB_DEFBUTTON1 "Tri_Player was built with Microsoft Visual C++ ${VC_MIN_VERSION} and requires that version or newer of the Microsoft Visual C++ x64 Runtime. It is not installed on this computer. Setup can download the latest supported runtime directly from Microsoft, verify its Authenticode signature, and install it now. Continue?" IDYES install_runtime
        Abort "The required Microsoft Visual C++ x64 Runtime was not installed."
install_runtime:
        DetailPrint "Downloading and installing the Microsoft Visual C++ x64 Runtime..."
        nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\setup-payload.ps1" -InstallVCRedist -MinimumVCRuntimeVersion "${VC_MIN_VERSION}"'
        Pop $R0
        ${If} $R0 != 0
            Abort "The Microsoft Visual C++ Runtime installation failed. See the installer details for more information."
        ${EndIf}
    ${ElseIf} $R0 != 0
        Abort "Could not determine whether the required Microsoft Visual C++ Runtime is installed."
    ${Else}
        DetailPrint "The required Microsoft Visual C++ x64 Runtime is already installed."
    ${EndIf}
FunctionEnd

Section "Tri_Player" SEC_MAIN
    SectionIn RO
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File /oname=setup-payload.ps1 "${PROJECT_ROOT}\installer\setup-payload.ps1"

    Call CheckInstallLocation
    Call CheckTriPlayerClosed
    Call InstallVCRuntimeIfNeeded

    DetailPrint "Downloading and verifying Tri_Player ${APP_VERSION}..."
    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\setup-payload.ps1" -InstallDirectory "$INSTDIR" -ReleaseTag "${APP_TAG}" -CoreAssetName "${CORE_ASSET_NAME}" -CoreAssetSize ${CORE_ASSET_SIZE} -CoreSha256 "${CORE_ASSET_SHA256}" -MpvTag "${MPV_TAG}" -MpvAssetName "${MPV_ASSET_NAME}" -MpvSha256 "${MPV_SHA256}" -MinimumVCRuntimeVersion "${VC_MIN_VERSION}"'
    Pop $R0
    ${If} $R0 != 0
        Abort "Tri_Player could not be installed. See the installer details for the error. Your previous installation was left in place."
    ${EndIf}

    IfFileExists "$INSTDIR\Tri_Player.exe" 0 install_failed
    IfFileExists "$INSTDIR\mpv-2.dll" 0 install_failed

    SetOutPath "$INSTDIR"
    WriteUninstaller "$INSTDIR\uninstall.exe"
    CreateDirectory "$SMPROGRAMS\Tri_Player"
    CreateShortCut "$SMPROGRAMS\Tri_Player\Tri_Player.lnk" "$INSTDIR\Tri_Player.exe" "" "$INSTDIR\Tri_Player.exe" 0 SW_SHOWNORMAL "" "Tri_Player"

    WriteRegStr HKCU "Software\KiirooLabs\Tri_Player" "InstallDir" "$INSTDIR"
    WriteRegStr HKCU "Software\KiirooLabs\Tri_Player" "Version" "${APP_VERSION}"
    WriteRegStr HKCU "Software\KiirooLabs\Tri_Player" "Channel" "${APP_CHANNEL}"

    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "DisplayName" "Tri_Player"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "DisplayVersion" "${APP_VERSION}"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "Publisher" "KiirooLabs"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "InstallLocation" "$INSTDIR"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "DisplayIcon" "$INSTDIR\Tri_Player.exe"
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "UninstallString" '"$INSTDIR\uninstall.exe"'
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "NoModify" 1
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player" "NoRepair" 1
    Goto install_done

install_failed:
    Abort "The installer completed its download step but the required application files are missing."

install_done:
SectionEnd

Section /o "Desktop shortcut" SEC_DESKTOP
    SetOutPath "$INSTDIR"
    CreateShortCut "$DESKTOP\Tri_Player.lnk" "$INSTDIR\Tri_Player.exe" "" "$INSTDIR\Tri_Player.exe" 0 SW_SHOWNORMAL "" "Tri_Player"
SectionEnd

Function un.CheckTriPlayerClosed
    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command "if (Get-Process -Name Tri_Player -ErrorAction SilentlyContinue) { exit 20 } else { exit 0 }"'
    Pop $R0
    ${If} $R0 == 20
        MessageBox MB_ICONEXCLAMATION "Tri_Player is still running. Close it before uninstalling."
        Abort "Uninstallation cancelled because Tri_Player is running."
    ${ElseIf} $R0 != 0
        MessageBox MB_ICONSTOP "Could not verify whether Tri_Player is running. Uninstallation has been cancelled."
        Abort
    ${EndIf}
FunctionEnd

Function un.onInit
    SetShellVarContext current
    SetRegView 64
    Call un.CheckTriPlayerClosed
FunctionEnd

Function un.DataPageCreate
    nsDialogs::Create 1018
    Pop $0
    ${If} $0 == error
        Abort
    ${EndIf}
    !insertmacro MUI_HEADER_TEXT "Preserve user data?" "Choose whether to remove Tri_Player's per-user data."
    ${NSD_CreateLabel} 0 0 100% 48u "By default, Tri_Player settings, logs, manga cache, Chrome profile, and AI runtime are kept in your user profile."
    Pop $0
    ${NSD_CreateCheckbox} 0 56u 100% 72u "Also delete Tri_Player user data in %LOCALAPPDATA%\Tri_Player and known legacy settings files in the install folder and %APPDATA%\Tri_Player. This includes settings, manga cache, Chrome profile, and AI files. This cannot be undone."
    Pop $UnDataCheckbox
    ${NSD_SetState} $UnDataCheckbox ${BST_UNCHECKED}
    nsDialogs::Show
FunctionEnd

Function un.DataPageLeave
    ${NSD_GetState} $UnDataCheckbox $UnDataState
FunctionEnd

Section "Uninstall"
    Call un.CheckTriPlayerClosed

    Delete "$SMPROGRAMS\Tri_Player\Tri_Player.lnk"
    RMDir "$SMPROGRAMS\Tri_Player"
    Delete "$DESKTOP\Tri_Player.lnk"

    Delete "$INSTDIR\Tri_Player.exe"
    Delete "$INSTDIR\mpv-2.dll"
    Delete "$INSTDIR\README.md"
    Delete "$INSTDIR\LICENSE"
    Delete "$INSTDIR\THIRD_PARTY_NOTICES.md"
    RMDir /r "$INSTDIR\THIRD_PARTY_LICENSES"
    RMDir /r "$INSTDIR\src"
    RMDir /r "$INSTDIR\resources"
    RMDir /r "$INSTDIR\docs"
    Delete "$INSTDIR\uninstall.exe"

    ${If} $UnDataState == ${BST_CHECKED}
        RMDir /r "$LOCALAPPDATA\Tri_Player"
        Delete "$INSTDIR\imgui.ini"
        Delete "$INSTDIR\tri_player.log"
        Delete "$INSTDIR\bookmarks.txt"
        Delete "$INSTDIR\browser_bookmarks.txt"
        Delete "$INSTDIR\devices.ini"
        Delete "$INSTDIR\keon2_calib.csv"
        Delete "$INSTDIR\keon2_calib_summary.csv"
        Delete "$APPDATA\Tri_Player\devices.ini"
        RMDir "$APPDATA\Tri_Player"
    ${EndIf}

    RMDir "$INSTDIR"
    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\Tri_Player"
    DeleteRegKey HKCU "Software\KiirooLabs\Tri_Player"
SectionEnd
