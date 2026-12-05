# Native Windows build of the DeadSouls-Windows folder (the counterpart of build_windows.sh, which
# cross-builds from Linux). No Visual Studio: clang-cl + lld-link from LLVM, the MSVC CRT + Windows SDK
# from xwin, everything else downloaded into $Win (default work\win, outside git).
#
#   powershell -ExecutionPolicy Bypass -File packaging\windows\build_windows.ps1 [toolchain] [engine] [launcher] [modules] [package]
#   (default: engine launcher modules package; "toolchain" sets up $Win once)
#
# Needs (winget): Git.Git, Kitware.CMake, Ninja-build.Ninja, LLVM.LLVM, Rustlang.Rustup, 7-Zip, Python 3.
# Private data (not in git): work\port60 (junctions into DeadSouls-private\lift + hard links to port\),
# work\EBOOT_60.elf, work\nchain_shapes.txt, work\shader_seed. See CLAUDE.md, "Dados privados".
# Environment: DS_WIN (toolchain dir), DS_BUILD (build output, e.g. on another drive), DS_OUT (package dir),
# DS_JOBS (parallel compiles; the module's lifted units take ~2-3 GB of RAM each).
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Steps)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$D     = (Resolve-Path "$PSScriptRoot\..\..").Path
$Win   = if ($env:DS_WIN)   { $env:DS_WIN }   else { "$D\work\win" }
$Build = if ($env:DS_BUILD) { $env:DS_BUILD } else { $Win }
$Out   = if ($env:DS_OUT)   { $env:DS_OUT }   else { "$Build\DeadSouls-Windows" }
$Jobs  = if ($env:DS_JOBS)  { [int]$env:DS_JOBS } else { [Math]::Max(1, [Environment]::ProcessorCount / 3) }
$Llvm  = if ($env:LLVM_ROOT) { $env:LLVM_ROOT } else { 'C:\Program Files\LLVM' }
$SevenZip = 'C:\Program Files\7-Zip'
if (-not $Steps) { $Steps = 'engine', 'launcher', 'modules', 'package' }
function Has($s) { $Steps -contains $s }

$env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
$Sdl2Ver = '2.32.10'; $GlslangVer = '16.2.0'; $VkHeadersVer = '1.4.321'
# glslang 16.2.0 WITH its optimizer (SPIRV-Tools at the commits of its known_good.json), as the Linux build's
# (nix) glslang: the shader cache keys include the SPIR-V glslang produces (the translator fingerprint), so a
# different glslang never hits the shipped shader seed (made on Linux) and every pipeline is built in play.
$SpvToolsCommit = 'fbe4f3ad913c44fe8700545f8ffe35d1382b7093'; $SpvHeadersCommit = '04f10f650d514df88b76d25e83db360142c7b174'
$Sysroot = "$Win\xwin\sysroot"
$fwd = { param($p) $p -replace '\\', '/' }

function Invoke-Native([string]$exe, [string[]]$a, [string]$log) {
    if ($log) { & $exe @a *> $log } else { & $exe @a }
    if ($LASTEXITCODE -ne 0) {
        if ($log) { Get-Content $log | Select-String 'error|FAILED' | Select-Object -First 20 | ForEach-Object { $_.Line } }
        throw "$exe failed (exit $LASTEXITCODE)" + $(if ($log) { ", see $log" })
    }
}

if (Has 'toolchain') {
    Write-Host '== toolchain'
    New-Item -ItemType Directory -Force "$Win\dl", "$Win\src" | Out-Null
    $get = {
        param($url, $file)
        if (-not (Test-Path "$Win\dl\$file")) { Invoke-WebRequest $url -OutFile "$Win\dl\$file" -UseBasicParsing }
    }
    & $get "https://github.com/libsdl-org/SDL/releases/download/release-$Sdl2Ver/SDL2-devel-$Sdl2Ver-VC.zip" 'sdl2.zip'
    & $get "https://github.com/KhronosGroup/glslang/archive/refs/tags/$GlslangVer.zip" "glslang-$GlslangVer.zip"
    & $get "https://github.com/KhronosGroup/SPIRV-Tools/archive/$SpvToolsCommit.zip" "spirv-tools-$SpvToolsCommit.zip"
    & $get "https://github.com/KhronosGroup/SPIRV-Headers/archive/$SpvHeadersCommit.zip" "spirv-headers-$SpvHeadersCommit.zip"
    & $get "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v$VkHeadersVer.zip" 'vkh.zip'
    & "$SevenZip\7z.exe" x "$Win\dl\sdl2.zip" "-o$Win\sdl2" -y | Out-Null
    if (-not (Test-Path "$Win\src\glslang-$GlslangVer\External\spirv-tools\external\spirv-headers")) {
        & "$SevenZip\7z.exe" x "$Win\dl\glslang-$GlslangVer.zip" "-o$Win\src" -y | Out-Null
        $ext = "$Win\src\glslang-$GlslangVer\External"
        & "$SevenZip\7z.exe" x "$Win\dl\spirv-tools-$SpvToolsCommit.zip" "-o$ext" -y | Out-Null
        Rename-Item "$ext\SPIRV-Tools-$SpvToolsCommit" 'spirv-tools'
        & "$SevenZip\7z.exe" x "$Win\dl\spirv-headers-$SpvHeadersCommit.zip" "-o$ext\spirv-tools\external" -y | Out-Null
        Rename-Item "$ext\spirv-tools\external\SPIRV-Headers-$SpvHeadersCommit" 'spirv-headers'
    }
    & "$SevenZip\7z.exe" x "$Win\dl\vkh.zip" "-o$Win\src" -y | Out-Null
    # the engine includes <SDL2/SDL.h>: sdl2-inc\SDL2\ holds the headers
    New-Item -ItemType Directory -Force "$Win\sdl2-inc\SDL2" | Out-Null
    Copy-Item "$Win\sdl2\SDL2-$Sdl2Ver\include\*" "$Win\sdl2-inc\SDL2\" -Force

    # MSVC CRT + Windows SDK. The plain splat layout needs symlinks (a privilege on Windows): use the
    # winsysroot layout, then rename the x86_64 lib dirs to the x64 that clang-cl/lld-link /winsysroot expect.
    if (-not (Test-Path $Sysroot)) {
        $rel = Invoke-RestMethod https://api.github.com/repos/Jake-Shadle/xwin/releases/latest -UseBasicParsing
        $asset = $rel.assets | Where-Object name -like '*x86_64-pc-windows-msvc*' | Select-Object -First 1
        & $get $asset.browser_download_url $asset.name
        & "$SevenZip\7z.exe" x "$Win\dl\$($asset.name)" "-o$Win\dl" -y | Out-Null
        Get-ChildItem "$Win\dl" -Filter *.tar | ForEach-Object { & "$SevenZip\7z.exe" x $_.FullName "-o$Win\xwin-bin" -y | Out-Null }
        $xwin = (Get-ChildItem "$Win\xwin-bin" -Recurse -Filter xwin.exe | Select-Object -First 1).FullName
        Write-Host '   xwin: downloading the MSVC CRT + Windows SDK (accepts the Microsoft license)'
        Invoke-Native $xwin @('--accept-license', '--arch', 'x86_64', '--cache-dir', "$Win\xwin-cache", 'splat',
            '--output', $Sysroot, '--use-winsysroot-style')
        Remove-Item "$Win\xwin-cache" -Recurse -Force -ErrorAction SilentlyContinue
        Get-Item "$Sysroot\VC\Tools\MSVC\*\lib\x86_64", "$Sysroot\Windows Kits\10\Lib\*\um\x86_64",
                 "$Sysroot\Windows Kits\10\Lib\*\ucrt\x86_64" | ForEach-Object { Rename-Item $_.FullName 'x64' }
    }
    # space-free paths for RUSTFLAGS (it splits on spaces: "Windows Kits")
    $libs = "$Win\xwin\libs"; New-Item -ItemType Directory -Force $libs | Out-Null
    foreach ($p in @(@('crt', "$Sysroot\VC\Tools\MSVC\*\lib\x64"), @('um', "$Sysroot\Windows Kits\10\Lib\*\um\x64"),
                     @('ucrt', "$Sysroot\Windows Kits\10\Lib\*\ucrt\x64"))) {
        if (-not (Test-Path "$libs\$($p[0])")) { cmd /c mklink /J "$libs\$($p[0])" (Get-Item $p[1]).FullName | Out-Null }
    }

    Copy-Item "$PSScriptRoot\toolchain-clangcl-native.cmake" "$Win\toolchain-clangcl.cmake" -Force
    if (-not (Test-Path "$Win\glslang16-install\lib\cmake\glslang")) {
        Write-Host "   glslang $GlslangVer + SPIRV-Tools (/MT)"
        Invoke-Native cmake @('-S', "$Win\src\glslang-$GlslangVer", '-B', "$Win\build-glslang16", '-G', 'Ninja',
            "-DCMAKE_TOOLCHAIN_FILE=$(& $fwd "$Win\toolchain-clangcl.cmake")", '-DCMAKE_BUILD_TYPE=Release',
            '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded', '-DBUILD_SHARED_LIBS=OFF', '-DENABLE_OPT=ON',
            '-DSPIRV_SKIP_TESTS=ON', '-DSPIRV_SKIP_EXECUTABLES=ON', '-DSPIRV_WERROR=OFF',
            '-DGLSLANG_TESTS=OFF', '-DGLSLANG_ENABLE_INSTALL=ON', '-DENABLE_GLSLANG_BINARIES=OFF', '-DENABLE_HLSL=ON',
            "-DCMAKE_INSTALL_PREFIX=$(& $fwd "$Win\glslang16-install")") "$Win\glslang-cfg.log"
        Invoke-Native ninja @('-C', "$Win\build-glslang16", 'install') "$Win\glslang-build.log"
    }
    rustup target add x86_64-pc-windows-msvc | Out-Null
}

if (Has 'engine') {
    Write-Host '== engine'
    $W = & $fwd $Win; $B = & $fwd "$Build\build-engine"
    Invoke-Native cmake @('-S', "$D\port", '-B', $B, '-G', 'Ninja', "-DCMAKE_TOOLCHAIN_FILE=$W/toolchain-clangcl.cmake",
        '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded', "-DPS3RECOMP_DIR=$(& $fwd "$D\engine")",
        '-DPS3RECOMP_RSX_VULKAN=ON', '-DPS3RECOMP_BUILD_TESTS=OFF', '-DPS3RECOMP_RL_ACHIEVEMENTS=OFF',
        "-DPS3RECOMP_VULKAN_INCLUDE_DIR=$W/src/Vulkan-Headers-$VkHeadersVer/include",
        "-DPS3RECOMP_SDL2_INCLUDE_PARENT=$W/sdl2-inc", "-DSDL2_DIR=$W/sdl2/SDL2-$Sdl2Ver/cmake",
        "-Dglslang_DIR=$W/glslang16-install/lib/cmake/glslang", '-DPS3RECOMP_REQUIRE_GUEST_PROGRAMS=ON',
        "-DSPIRV-Tools-opt_DIR=$W/glslang16-install/SPIRV-Tools-opt/cmake", "-DSPIRV-Tools_DIR=$W/glslang16-install/SPIRV-Tools/cmake",
        '-DCMAKE_C_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG /Z7', '-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG',
        '-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/INCREMENTAL:NO /DEBUG /OPT:REF /OPT:ICF') "$Build\engine-cfg.log"
    Invoke-Native ninja @('-C', $B, '-j', "$([Environment]::ProcessorCount - 2)", 'KenzanRecomp') "$Build\engine-build.log"
}

if (Has 'launcher') {
    Write-Host '== launcher'
    $libs = "$Win\xwin\libs"
    $env:CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER = "$Llvm\bin\lld-link.exe"
    # LIB reaches lld-link for the build scripts too (with --target, RUSTFLAGS only reaches the target crates)
    $env:LIB = "$libs\crt;$libs\um;$libs\ucrt"
    # --remap-path-prefix: no C:\Users\<name> (the cargo registry paths of panic messages) in the exe
    $env:RUSTFLAGS = "-Lnative=$libs\crt -Lnative=$libs\um -Lnative=$libs\ucrt -Ctarget-feature=+crt-static --remap-path-prefix=$($env:USERPROFILE)=~"
    Push-Location "$D\launcher"
    try { Invoke-Native cargo @('build', '--release', '--target', 'x86_64-pc-windows-msvc', '--target-dir', "$Build\launcher-target") "$Build\launcher.log" }
    finally { Pop-Location; Remove-Item Env:RUSTFLAGS, Env:LIB }
}

if (Has 'modules') {
    foreach ($f in '60', '30') {   # 30 = the game as shipped (work\port30 -> lift\recompiled30)
        Write-Host "== game module ($f)"
        if (-not (Test-Path "$D\work\port$f\recompiled")) { throw "work\port$f is missing: set up the private data first (CLAUDE.md)" }
        Invoke-Native python @('-I', "$D\tools\build_module.py", '--port', "$D\work\port$f", '--engine', "$D\engine",
            '--out', "$Build\module$f", '--dll-dir', "$Build\m$f", '--llvm', $Llvm, '--host', 'windows',
            '--jobs', "$Jobs") "$Build\mod$f.log"
        Get-Content "$Build\mod$f.log" -Tail 1
    }
}

if (Has 'package') {
    Write-Host "== package -> $Out"
    if (Test-Path $Out) { Remove-Item $Out -Recurse -Force }
    New-Item -ItemType Directory -Force "$Out\engine", "$Out\licenses" | Out-Null
    Copy-Item "$Build\launcher-target\x86_64-pc-windows-msvc\release\deadsouls-launcher.exe" "$Out\Dead Souls Launcher.exe"
    Copy-Item "$Build\build-engine\KenzanRecomp.exe", "$Win\sdl2\SDL2-$Sdl2Ver\lib\x64\SDL2.dll" "$Out\engine\"
    Copy-Item "$Build\m60\Infamous2Game.dll" "$Out\engine\KenzanGame_60.dll"
    Copy-Item "$D\work\EBOOT_60.elf" "$Out\engine\"
    Copy-Item "$Build\m30\Infamous2Game.dll" "$Out\engine\KenzanGame.dll"
    Copy-Item "$D\work\EBOOT.elf" "$Out\engine\"
    # defaults.env: run.sh's settings, as the Linux script makes them (needs Git Bash). run.sh turns the
    # park watch off only when work/parkwatch_off exists, as it does on the Linux machine.
    $bash = 'C:\Program Files\Git\bin\bash.exe'
    if (-not (Test-Path "$D\work\parkwatch_off")) { New-Item -ItemType File "$D\work\parkwatch_off" | Out-Null }
    $envOut = & $bash -c "cd '$(& $fwd $D)' && T=`$(mktemp -d) && env -i HOME=`"`$T`" PATH=`"`$PATH`" KZ_PRINT_ENV=1 bash run.sh 2>/dev/null; rm -rf `"`$T`""
    $envOut | Where-Object { $_ -match '^(PS3|DS_|KZ_|GCM_|RSX_|PXN_|SPU_|ENG_)' -and $_ -notmatch '=/' -and
                             $_ -notmatch '^(KZ_PRINT_ENV|PS3_FTRACE|PS3_JOBREC)' } | Sort-Object |
        Set-Content -Encoding ascii "$Out\engine\defaults.env"
    Write-Host "   defaults.env: $((Get-Content "$Out\engine\defaults.env").Count) settings"
    if (Test-Path "$D\work\nchain_shapes.txt") { Copy-Item "$D\work\nchain_shapes.txt" "$Out\engine\" }
    # shaders translated before release (tools/make_shader_seed.py; engine PS3RECOMP_VK_SHADER_SEED)
    if (Test-Path "$D\work\shader_seed\seed.lst") { Copy-Item "$D\work\shader_seed" "$Out\engine\shader_seed" -Recurse }
    Copy-Item "$SevenZip\7z.exe", "$SevenZip\7z.dll" "$Out\engine\"
    Copy-Item "$SevenZip\License.txt" "$Out\licenses\7-Zip-License.txt"
    Copy-Item "$Win\sdl2\SDL2-$Sdl2Ver\LICENSE.txt" "$Out\licenses\SDL2-License.txt"
    Copy-Item "$D\launcher\assets\OFL-ShipporiMincho.txt" "$Out\licenses\"
    Copy-Item "$D\packaging\licenses\*" "$Out\licenses\"   # engine, glslang, SPIRV-Tools, ImGui, SMAA...
    $mb = (Get-ChildItem $Out -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
    Write-Host ("   {0:N0} MB" -f $mb)
}
