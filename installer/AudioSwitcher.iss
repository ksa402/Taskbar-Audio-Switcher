#define AppName "Taskbar Audio Switcher"
#define AppVersion "1.0.12"
#define AppExeName "AudioSwitcher.exe"

[Setup]
AppId={{8D4F6A2E-1B3C-4E9A-9F7D-2C8B1E5A4F10}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=Sohaib
DefaultDirName={localappdata}\Programs\TaskbarAudioSwitcher
DisableProgramGroupPage=yes
OutputDir=..\dist
OutputBaseFilename=AudioSwitcher-Setup-{#AppVersion}
SetupIconFile=..\res\app.ico
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=no
UninstallDisplayIcon={app}\{#AppExeName}

[Tasks]
Name: "autostart"; Description: "Start automatically with Windows"; GroupDescription: "Additional options:"

[Files]
Source: "..\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExeName}"

[Run]
Filename: "{app}\{#AppExeName}"; Description: "Launch {#AppName}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "taskkill.exe"; Parameters: "/F /IM {#AppExeName}"; Flags: runhidden waituntilterminated; RunOnceId: "KillApp"
; Bring back any speakers/microphones that "only one device" mode had hidden
Filename: "{app}\{#AppExeName}"; Parameters: "--restore-devices"; Flags: runhidden waituntilterminated; RunOnceId: "RestoreDevices"

[Code]
// The app's host window is message-only, so Setup's automatic "close applications" step cannot
// reach it. Ask it to close here, and end the process only if it is still running afterwards.
const
  MessageOnlyParent = $FFFFFFFD;  // HWND_MESSAGE
  CloseMessage = $0010;           // WM_CLOSE

function FindWindowEx(Parent, After: HWND; ClassName, WindowName: String): HWND;
  external 'FindWindowExW@user32.dll stdcall';

function AppWindow(): HWND;
begin
  Result := FindWindowEx(MessageOnlyParent, 0, 'AudioSwitcherHostWnd', '{#AppName}');
end;

procedure QuitRunningApp();
var
  Wnd: HWND;
  Tries, Code: Integer;
begin
  Wnd := AppWindow();
  if Wnd <> 0 then
  begin
    PostMessage(Wnd, CloseMessage, 0, 0);
    Tries := 0;
    while (AppWindow() <> 0) and (Tries < 30) do
    begin
      Sleep(100);
      Tries := Tries + 1;
    end;
    Sleep(500);
  end;
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM {#AppExeName}', '', SW_HIDE, ewWaitUntilTerminated, Code);
  Sleep(300);
end;

procedure RemoveOwnAutostart();
var
  Value: String;
begin
  // only our own value, never the Run key itself: other programs keep their entries
  if RegQueryStringValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TaskbarAudioSwitcher', Value) and
     (CompareText(Value, '"' + ExpandConstant('{app}\{#AppExeName}') + '"') = 0) then
    RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TaskbarAudioSwitcher');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssInstall then
    QuitRunningApp();
  if CurStep = ssPostInstall then
  begin
    if WizardIsTaskSelected('autostart') then
    begin
      RegWriteStringValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TaskbarAudioSwitcher', '"' + ExpandConstant('{app}\{#AppExeName}') + '"');
      RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run', 'TaskbarAudioSwitcher');
      RegWriteDWordValue(HKCU, 'Software\TaskbarAudioSwitcher', 'AutostartWanted', 1);
    end;
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RemoveOwnAutostart();
end;
