[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string] $Configuration = 'Release',
    [switch] $WithoutLisp,
    [switch] $InstallLLVM,
    [switch] $Clean,
    # kg-gui.exe beside kg.exe (doc/plans/2026-12-08-kg-gui.md, slice 5).
    [switch] $Gui,
    # kg-<version>-windows-x64.zip: both executables, the optional Lisp
    # packages and a README-windows.txt.  Implies -Gui.
    [switch] $Package,
    # Drive the built kg.exe -G over pipes (utils/win_frontend_smoke.py).
    [switch] $Test
)

$ErrorActionPreference = 'Stop'
if ($Package) { $Gui = $true }
$root = (Resolve-Path (Join-Path $PSScriptRoot '.')).Path
$out = Join-Path $root (Join-Path 'build\windows' $Configuration)

if ($Clean -and (Test-Path $out)) {
    Remove-Item -Recurse -Force $out
}
New-Item -ItemType Directory -Force $out | Out-Null
Remove-Item (Join-Path $out '*.obj'), (Join-Path $out 'kg.exe'),
    (Join-Path $out 'kg-gui.exe') `
    -Force -ErrorAction SilentlyContinue

$clang = @(
    (Join-Path ${env:ProgramFiles} 'LLVM\bin\clang-cl.exe'),
    (Join-Path ${env:ProgramFiles(x86)} 'LLVM\bin\clang-cl.exe')
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $clang -and $InstallLLVM) {
    & winget install --id LLVM.LLVM -e --source winget --silent `
        --accept-package-agreements --accept-source-agreements
    if ($LASTEXITCODE -ne 0) {
        throw "winget could not install LLVM (exit code $LASTEXITCODE)"
    }
    $clang = @(
        (Join-Path ${env:ProgramFiles} 'LLVM\bin\clang-cl.exe'),
        (Join-Path ${env:ProgramFiles(x86)} 'LLVM\bin\clang-cl.exe')
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $clang) {
    throw 'clang-cl.exe was not found. Install LLVM (winget install LLVM.LLVM) or pass -InstallLLVM.'
}

$vcvars = $null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path $vswhere) {
    # -products * is what finds a Build Tools install (no IDE product).
    $vsroot = & $vswhere -latest -products * -property installationPath |
        Select-Object -First 1
    if ($vsroot) {
        $candidate = Join-Path $vsroot 'VC\Auxiliary\Build\vcvarsall.bat'
        if (Test-Path $candidate) { $vcvars = $candidate }
    }
}
if (-not $vcvars) {
    $vcvars = @(
        (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat'),
        (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat'),
        (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat')
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $vcvars) {
    throw 'vcvarsall.bat was not found. Install the Visual Studio C++ build tools first.'
}

# Run a command line in a cmd.exe that has the MSVC environment.  Windows
# PowerShell 5.1 turns any stderr line of a native command into an error
# record, and under $ErrorActionPreference = 'Stop' a mere warning would
# abort the script; so the preference is relaxed around the call, stderr is
# folded into the output as text, and only a nonzero exit status fails.
function Invoke-Msvc([string] $What, [string] $Dir, [string] $Command) {
    $line = "call `"$vcvars`" x64 >nul && cd /d `"$Dir`" && $Command"
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & cmd.exe /d /s /c $line 2>&1 | ForEach-Object { Write-Host "$_" }
        $code = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $saved
    }
    if ($code -ne 0) {
        throw "$What failed (exit code $code)"
    }
}

# What this port builds: the Makefile's WITH_LSP=0 WITH_DAP=0
# WITH_TREE_SITTER=0 configuration.  The language-server and debugger
# clients spawn their servers through fork-based kg_process_spawn_bidi(),
# which is not ported, and tree-sitter needs dlopen().  Each of these is a
# facade that answers "not compiled in" without them.
$disabled = '^(lsp_(transport|uri|client|server|sync|req|edit)|' +
    'dap_(transport|client|config|session|breakpoint|exec|decor|java|ui)|' +
    'framed_io|json|announce|syntax_tree_sitter(_lang)?)\.c$'
$lispOnly = '^lisp_(?!core\.c$).*\.c$'
$required = @('fe\tiny-regex-c\re.c')
if (-not $WithoutLisp) {
    $required += @('fe\fe.c', 'fe\fe_eval.c', 'fe\fe_run.c', 'fe\fe_unwind.c')
}
foreach ($path in $required) {
    if (-not (Test-Path (Join-Path $root $path))) {
        throw "Required submodule source is missing: $path. Run git submodule update --init --recursive."
    }
}
$sources = @(Get-ChildItem (Join-Path $root 'src\*.c') |
    Where-Object {
        $_.Name -notmatch $disabled -and
        ((-not $WithoutLisp) -or $_.Name -notmatch $lispOnly)
    } | ForEach-Object { $_.FullName })
$sources += Join-Path $root 'fe\tiny-regex-c\re.c'
if (-not $WithoutLisp) {
    $sources += @('fe', 'fe_eval', 'fe_run', 'fe_unwind') |
        ForEach-Object { Join-Path $root "fe\$_.c" }
}

$version = (Select-String -Path (Join-Path $root 'src\def.h') `
        -Pattern '^#define KG_VERSION "([0-9.]+)"').Matches[0].Groups[1].Value
$vparts = @($version.Split('.')) + @('0', '0', '0') | Select-Object -First 4
Set-Content -Encoding ASCII (Join-Path $out 'kg-version.h') @(
    ('#define KG_VERSION_STR "{0}"' -f $version),
    ('#define KG_VERSION_NUM {0}' -f ($vparts -join ','))
)

$flags = @(
    '/nologo', '/clang:-std=c2x', '/W3',
    '/D_CRT_SECURE_NO_WARNINGS', '/D_CRT_NONSTDC_NO_DEPRECATE',
    ('/I"{0}\src"' -f $root), ('/I"{0}\fe\tiny-regex-c"' -f $root)
)
if (-not $WithoutLisp) {
    $flags += '/DKG_USE_LISP=1'
}
if ($Configuration -eq 'Debug') {
    $flags += @('/Od', '/Zi')
}
else {
    $flags += '/O2'
}

# A response file: the file list outgrows cmd.exe's 8191-character line.
$rsp = Join-Path $out 'compile.rsp'
Set-Content -Encoding ASCII $rsp (@($flags) + @($sources | ForEach-Object { '"' + $_ + '"' }))
Invoke-Msvc 'C compilation' $out "`"$clang`" @`"$rsp`" /c"

# Icon, UTF-8 manifest and version resource (gui/win32/*.rc).  rc.exe comes
# from the MSVC environment.
function Build-Resource([string] $Name) {
    $res = Join-Path $out "$Name.res"
    Invoke-Msvc "Resource $Name" $out ("rc.exe /nologo /I`"$out`" /Fo`"$res`" " +
        "`"$root\gui\win32\$Name.rc`"")
    return $res
}

$objects = @(Get-ChildItem (Join-Path $out '*.obj') | ForEach-Object { '"' + $_.FullName + '"' })
$objects += '"' + (Build-Resource 'kg') + '"'
Set-Content -Encoding ASCII (Join-Path $out 'link.rsp') $objects
$debugLink = if ($Configuration -eq 'Debug') { ' /link /DEBUG' } else { '' }
Invoke-Msvc 'Link' $out "`"$clang`" /nologo /Fe:kg.exe @link.rsp$debugLink"
Write-Host "Built $([IO.Path]::GetFullPath((Join-Path $out 'kg.exe')))"

if ($Gui) {
    # The portable half (vtgrid, keys, pointer, config), the Windows child
    # process, the toolkit file, and kg's own width.obj and base64.obj so
    # the GUI and the editor agree on glyph widths.  Own directory: kg's
    # link takes every *.obj in $out.
    $guiOut = Join-Path $out 'gui'
    New-Item -ItemType Directory -Force $guiOut | Out-Null
    Remove-Item (Join-Path $guiOut '*') -Force -ErrorAction SilentlyContinue
    $guiSources = @('vtgrid.c', 'keys.c', 'pointer.c', 'config.c') |
        ForEach-Object { Join-Path $root "gui\$_" }
    $guiSources += Join-Path $root 'gui\win32\child.c'
    $guiSources += Join-Path $root 'gui\win32\kg-gui.c'
    $guiFlags = @($flags) + @(
        ('/I"{0}\gui"' -f $root),
        ('/DKG_VERSION_STRING=\"{0}\"' -f $version),
        ('/Fo"{0}/"' -f $guiOut)
    )
    $guiRsp = Join-Path $guiOut 'compile.rsp'
    Set-Content -Encoding ASCII $guiRsp (@($guiFlags) + @($guiSources | ForEach-Object { '"' + $_ + '"' }))
    Invoke-Msvc 'GUI compilation' $out "`"$clang`" @`"$guiRsp`" /c"
    $guiObjects = @(Get-ChildItem (Join-Path $guiOut '*.obj') | ForEach-Object { '"' + $_.FullName + '"' })
    $guiObjects += '"' + (Join-Path $out 'width.obj') + '"'
    $guiObjects += '"' + (Join-Path $out 'base64.obj') + '"'
    $guiObjects += '"' + (Build-Resource 'kg-gui') + '"'
    Set-Content -Encoding ASCII (Join-Path $guiOut 'link.rsp') $guiObjects
    Invoke-Msvc 'GUI link' $out ("`"$clang`" /nologo /Fe:kg-gui.exe @`"$guiOut\link.rsp`" " +
        '/link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib')
    Write-Host "Built $([IO.Path]::GetFullPath((Join-Path $out 'kg-gui.exe')))"
}

if ($Test) {
    $python = (Get-Command python, python3 -ErrorAction SilentlyContinue |
        Select-Object -First 1).Source
    if (-not $python) {
        throw '-Test needs python on PATH'
    }
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $smoke = @((Join-Path $out 'kg.exe'))
    if ($Gui) { $smoke += Join-Path $out 'kg-gui.exe' }
    & $python (Join-Path $root 'utils\win_frontend_smoke.py') @smoke 2>&1 |
        ForEach-Object { Write-Host "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $saved
    if ($code -ne 0) {
        throw "kg -G smoke test failed (exit code $code)"
    }
}

if ($Package) {
    $stage = Join-Path $root "build\windows\kg-$version-windows-x64"
    $zip = "$stage.zip"
    Remove-Item -Recurse -Force $stage, $zip -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force (Join-Path $stage 'lisp') | Out-Null
    Copy-Item (Join-Path $out 'kg.exe'), (Join-Path $out 'kg-gui.exe'),
        (Join-Path $root 'LICENSE') $stage
    # lisp/prelude.el is compiled into kg.exe; the rest are optional
    # packages a user (require)s, which have to be files.
    Get-ChildItem (Join-Path $root 'lisp\*.el') |
        Where-Object { $_.Name -ne 'prelude.el' } |
        Copy-Item -Destination (Join-Path $stage 'lisp')
    Set-Content -Encoding ASCII (Join-Path $stage 'README-windows.txt') @(
        "kg $version for Windows (x64)",
        '',
        'kg-gui.exe   kg in a window.  Double-click it, or run: kg-gui.exe [file ...]',
        'kg.exe       the editor itself, for a terminal (Windows Terminal, conhost).',
        '             kg-gui.exe finds kg.exe beside itself; keep the two together.',
        '',
        'No installer: unzip anywhere.  Put the folder on PATH to run kg from a shell.',
        '',
        'Optional Lisp packages are in lisp\.  To use them, add this to your init',
        'file (%USERPROFILE%\.config\kg\init.el, or $XDG_CONFIG_HOME\kg\init.el):',
        '',
        '    (add-to-load-path "C:/path/to/this/folder/lisp")',
        '    (require ''pipeline)',
        '',
        'kg-gui settings (font, size, colours) go in %APPDATA%\kg\gui.conf; see',
        'the project README.  LSP, the debugger and tree-sitter are not part of',
        'the Windows build.'
    )
    # Entry by entry, with forward slashes: Compress-Archive and
    # ZipFile.CreateFromDirectory under Windows PowerShell 5.1 both write
    # backslashes, which other unzip tools take literally.
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $stream = [IO.File]::Create($zip)
    $archive = New-Object IO.Compression.ZipArchive($stream, [IO.Compression.ZipArchiveMode]::Create)
    Get-ChildItem $stage -Recurse -File | ForEach-Object {
        $name = $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
            $archive, $_.FullName, $name, [IO.Compression.CompressionLevel]::Optimal)
    }
    $archive.Dispose()
    $stream.Dispose()
    Write-Host "Packaged $zip"
}
