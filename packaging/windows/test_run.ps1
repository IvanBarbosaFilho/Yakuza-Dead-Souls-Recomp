# Test run of a DeadSouls-Windows package without the launcher: the same environment the launcher builds
# (engine\defaults.env + the fixed paths of launcher/src/layout.rs play_command), plus extra KEY=VALUE pairs,
# killed after -Seconds. Logs go to <package>\work\logs\last_test_{out,err}.txt (the player's last_run_* stay).
#   powershell -File packaging\windows\test_run.ps1 -Pkg D:\DeadSouls\DeadSouls-Windows -Seconds 40 PS3_POLLTOP=5
#   -Exe / -Module: another engine exe / game module to A/B against the package's.
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Pkg = 'D:\DeadSouls\DeadSouls-Windows',
    [int]$Seconds = 40,
    [string]$Exe,
    [string]$Module,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Extra
)
$ErrorActionPreference = 'Stop'
$eng = "$Pkg\engine"; $w = "$Pkg\work"
if (-not $Exe) { $Exe = "$eng\KenzanRecomp.exe" }
if (-not $Module) { $Module = "$eng\KenzanGame_60.dll" }
foreach ($d in 'hdd0', 'hdd1', 'no_flash', 'logs', 'cache\spirv') { New-Item -ItemType Directory -Force "$w\$d" | Out-Null }
if (-not (Test-Path "$w\nchain_shapes.txt")) { Copy-Item "$eng\nchain_shapes.txt" "$w\" }

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $Exe
$psi.Arguments = '"' + "$eng\EBOOT_60.elf" + '"'
$psi.WorkingDirectory = $w
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$e = $psi.EnvironmentVariables
foreach ($line in Get-Content "$eng\defaults.env") {
    $i = $line.IndexOf('='); if ($i -gt 0 -and -not $line.StartsWith('#')) { $e[$line.Substring(0, $i).Trim()] = $line.Substring($i + 1) }
}
$fixed = [ordered]@{
    PS3_VFS_ROOT = "$Pkg\game"; PS3_GAME_MODULE = $Module; PS3_HDD0_ROOT = "$w\hdd0"; PS3_HDD1_ROOT = "$w\hdd1"
    PS3_DEV_FLASH = "$w\no_flash"; PS3_TOGGLE_FILE = "$w\toggles.txt"; KZ_WATCHR_TRIGGER = "$w\kzwatchr_now"
    DS_NATIVE_CHAIN_SHAPES_FILE = "$w\nchain_shapes.txt"; PS3RECOMP_VK_WINDOW = '1'; PS3RECOMP_SPIRV_CACHE = "$w\cache\spirv"
    PS3_VERBOSE = '0'; KZ_INI = "$Pkg\deadsouls.ini"; PS3_INPUT_MAP = "$Pkg\input.toml"; KZ_FPS = '60'
    PS3_LOOSE_MODS_DIR = "$Pkg\mods"; PS3RECOMP_VK_SHADER_SEED = "$eng\shader_seed"
}
foreach ($k in $fixed.Keys) { $e[$k] = $fixed[$k] }
foreach ($kv in $Extra) { $i = $kv.IndexOf('='); if ($i -gt 0) { $e[$kv.Substring(0, $i)] = $kv.Substring($i + 1) } }

$outF = "$w\logs\last_test_out.txt"; $errF = "$w\logs\last_test_err.txt"
$p = [System.Diagnostics.Process]::Start($psi)
$oT = $p.StandardOutput.ReadToEndAsync(); $eT = $p.StandardError.ReadToEndAsync()
$exited = $p.WaitForExit($Seconds * 1000)
if (-not $exited) { $p.Kill(); $p.WaitForExit() }
[IO.File]::WriteAllText($outF, $oT.Result); [IO.File]::WriteAllText($errF, $eT.Result)
"{0} after {1}s; err log {2} lines" -f $(if ($exited) { "exited $($p.ExitCode)" } else { 'killed' }), $Seconds, ((Get-Content $errF | Measure-Object -Line).Lines)
