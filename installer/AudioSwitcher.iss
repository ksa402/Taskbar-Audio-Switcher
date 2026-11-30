#define AppName "Taskbar Audio Switcher"
#define AppVersion "1.0.0"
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
CloseApplications=yes
UninstallDisplayIcon={app}\{#AppExeName}

[Tasks]
Name: "autostart"; Description: "Start automatically with Windows"; GroupDescription: "Additional options:"

[Files]
Source: "..\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExeName}"

[Run]
Filename: "powershell.exe"; Parameters: "-NoProfile -WindowStyle Hidden -Command ""New-Item -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Force | Out-Null; Set-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'TaskbarAudioSwitcher' -Value ('\""' + '{app}\{#AppExeName}' + '\""')"""; Tasks: autostart; Flags: runhidden waituntilterminated
Filename: "{app}\{#AppExeName}"; Description: "Launch {#AppName}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "taskkill.exe"; Parameters: "/F /IM {#AppExeName}"; Flags: runhidden waituntilterminated
Filename: "powershell.exe"; Parameters: "-NoProfile -WindowStyle Hidden -Command ""Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'TaskbarAudioSwitcher' -ErrorAction SilentlyContinue"""; Flags: runhidden waituntilterminated
