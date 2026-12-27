; Inno Setup 6 recipe for the PluginRack Windows x64 installer.
; Compile it through tools/packaging/package.ps1, which passes every define
; below and stages the app, the Microsoft runtime and the notices.
; The installer never touches %APPDATA%\PluginRack, so upgrades and uninstalls
; keep saves, snapshots, device settings and recordings.

#ifndef AppNumericVersion
  #error AppNumericVersion define is required (numeric, for example 2.4.0)
#endif
#ifndef AppDisplayVersion
  #define AppDisplayVersion AppNumericVersion
#endif
#ifndef SourceDir
  #error SourceDir define is required
#endif
#ifndef OutputDir
  #error OutputDir define is required
#endif
#ifndef RuntimeInstaller
  #error RuntimeInstaller define is required
#endif

#if VER < EncodeVer(6,3)
  #error Inno Setup 6.3 or newer is required to build the installer
#endif

#define AppName "PluginRack"
#define AppExeName "PluginRack.exe"
#define AppPublisher "the PluginRack authors"
#define AppUrl "https://github.com/PixelAxolotl/PluginRack"

[Setup]
AppId={{62FFFB91-C461-44A7-B34F-550969295991}
AppName={#AppName}
AppVersion={#AppDisplayVersion}
AppVerName={#AppName} {#AppDisplayVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppUrl}
AppSupportURL={#AppUrl}/issues
AppUpdatesURL={#AppUrl}/releases
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
LicenseFile=..\..\LICENSE
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
MinVersion=10.0
OutputDir={#OutputDir}
OutputBaseFilename=PluginRack-{#AppDisplayVersion}-win64-setup
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppExeName}
VersionInfoVersion={#AppNumericVersion}
VersionInfoProductTextVersion={#AppDisplayVersion}

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#RuntimeInstaller}"; DestDir: "{tmp}"; Flags: deleteafterinstall

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExeName}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Run]
; The runtime is also shipped beside the exe, so this only repairs machines
; where a system-wide runtime is missing or older than the bundled one.
Filename: "{tmp}\vc_redist.x64.exe"; Parameters: "/install /quiet /norestart"; StatusMsg: "Installing Microsoft Visual C++ runtime..."; Check: NeedsVCRuntime; Flags: waituntilterminated
Filename: "{app}\{#AppExeName}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent

[Code]
function FileNeedsUpdate(const InstalledPath: String; const BundledPath: String): Boolean;
var
  InstalledVersion, BundledVersion: Int64;
begin
  if not FileExists(InstalledPath) then
  begin
    Result := True;
    Exit;
  end;
  if not GetPackedVersion(InstalledPath, InstalledVersion) then
  begin
    Result := True;
    Exit;
  end;
  if not GetPackedVersion(BundledPath, BundledVersion) then
  begin
    Result := True;
    Exit;
  end;
  Result := ComparePackedVersion(InstalledVersion, BundledVersion) < 0;
end;

function NeedsVCRuntime: Boolean;
begin
  // Run the redistributable when any runtime DLL is missing or older than the
  // copy installed beside the exe.
  Result :=
    FileNeedsUpdate(ExpandConstant('{sys}\vcruntime140.dll'), ExpandConstant('{app}\vcruntime140.dll')) or
    FileNeedsUpdate(ExpandConstant('{sys}\vcruntime140_1.dll'), ExpandConstant('{app}\vcruntime140_1.dll')) or
    FileNeedsUpdate(ExpandConstant('{sys}\msvcp140.dll'), ExpandConstant('{app}\msvcp140.dll'));
end;
