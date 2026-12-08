; TaskbarPlayer installer (Inno Setup 6). Built by build.bat:  ISCC /DAppVersion=x.y.z installer\TaskbarPlayer.iss
; Per-user install (no admin prompt) into %LOCALAPPDATA%\Programs\TaskbarPlayer, so the app can update itself.

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif

[Setup]
AppId={{6F2B8C1E-4D3A-4E7B-9A51-7C2D0E9B4F13}
AppName=TaskbarPlayer
AppVersion={#AppVersion}
AppVerName=TaskbarPlayer {#AppVersion}
AppPublisher=Afonso Ribeiro
AppPublisherURL=https://github.com/afonsoribeirodev/TaskbarPlayer
AppSupportURL=https://github.com/afonsoribeirodev/TaskbarPlayer/issues
AppUpdatesURL=https://github.com/afonsoribeirodev/TaskbarPlayer/releases
VersionInfoVersion={#AppVersion}
PrivilegesRequired=lowest
DefaultDirName={localappdata}\Programs\TaskbarPlayer
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
UninstallDisplayIcon={app}\TaskbarPlayer.exe
UninstallDisplayName=TaskbarPlayer
SetupIconFile=..\res\app.ico
OutputDir=..\build
OutputBaseFilename=TaskbarPlayer-Setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
CloseApplications=no

[Languages]
Name: "pt"; MessagesFile: "compiler:Languages\Portuguese.isl"
Name: "en"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
pt.Autostart=Iniciar com o Windows
en.Autostart=Start with Windows
pt.LaunchNow=Abrir o TaskbarPlayer agora
en.LaunchNow=Open TaskbarPlayer now

[Tasks]
Name: "autostart"; Description: "{cm:Autostart}"

[Files]
Source: "..\build\TaskbarPlayer.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{userprograms}\TaskbarPlayer"; Filename: "{app}\TaskbarPlayer.exe"

[Registry]
; Same value the app's own "Start with Windows" menu item writes.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "TaskbarPlayer"; ValueData: """{app}\TaskbarPlayer.exe"""; Tasks: autostart; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\TaskbarPlayer"; Flags: uninsdeletekey

[Run]
Filename: "{app}\TaskbarPlayer.exe"; Description: "{cm:LaunchNow}"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
Type: files; Name: "{app}\TaskbarPlayer.exe.old"
Type: files; Name: "{app}\TaskbarPlayer.exe.new"

[Code]
// The app has no window to close politely from here; stop it so its exe can be replaced or removed.
procedure StopApp();
var
  Code: Integer;
begin
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM TaskbarPlayer.exe', '', SW_HIDE, ewWaitUntilTerminated, Code);
  Sleep(300);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopApp();
  Result := '';
end;

function InitializeUninstall(): Boolean;
begin
  StopApp();
  Result := True;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  // "Start with Windows" may have been turned on from the app's menu instead of by setup.
  if CurUninstallStep = usPostUninstall then
    RegDeleteValue(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TaskbarPlayer');
end;
