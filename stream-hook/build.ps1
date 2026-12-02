param(
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Dkp  = $env:DEVKITPRO
if (-not $Dkp -or $Dkp -eq "/opt/devkitpro" -or -not (Test-Path $Dkp)) {
    if (Test-Path "C:\devkitPro") {
        $Dkp = "C:\devkitPro"
    }
}
$Bin     = "$Dkp\devkitA64\bin"
$Gcc     = "$Bin\aarch64-none-elf-gcc.exe"
$Gxx     = "$Bin\aarch64-none-elf-g++.exe"
$Elf2Nso = "$Dkp\tools\bin\elf2nso.exe"

$LibounceInc  = "$Dkp\libounce\include"
$LibkaihenInc = "$Root\include"
$SrcRoot      = "$Root\source"
$BuildDir     = "$Root\build"
$Nso          = "$Root\subsdk9"

if ($Clean) {
    Write-Host "Cleaning stream-hook..."
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $BuildDir, $Nso
    Write-Host "Clean complete."
    exit 0
}

New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$Arch = @("-mcpu=cortex-a78c+crypto", "-mtp=soft", "-fPIC", "-fvisibility=hidden")
$CommonDefs = @(
    "-D__SWITCH__", "-D__SWITCH2__", "-D__RTLD_6XX__",
    "-DEXL_LOAD_KIND=Module", "-DEXL_LOAD_KIND_ENUM=2",
    "-DEXL_PROGRAM_ID=0x0"
)

$IncFlags = @(
    "-I$SrcRoot",
    "-I$SrcRoot\lib",
    "-I$SrcRoot\nn",
    "-I$SrcRoot\program",
    "-I$SrcRoot\rtld",
    "-I$LibounceInc",
    "-I$LibkaihenInc"
)

$CFlags   = @("-g", "-Wall", "-Werror", "-O3", "-ffunction-sections", "-fdata-sections", "-Wno-format-zero-length") + $Arch + $CommonDefs + $IncFlags
$CxxFlags = $CFlags + @("-fno-rtti", "-fno-exceptions", "-fno-asynchronous-unwind-tables", "-fno-unwind-tables", "-std=gnu++23")
$AsFlags  = @("-g") + $Arch + $CommonDefs + $IncFlags

$Objs = @()

Get-ChildItem -Path $SrcRoot -Recurse -File | Where-Object { $_.Extension -in ".c", ".cpp", ".s", ".S" } | Sort-Object FullName | ForEach-Object {
    $rel = $_.FullName.Substring($SrcRoot.Length + 1) -replace '[\\/:]', '_'
    $obj = Join-Path $BuildDir "$rel.o"
    $Objs += $obj
    if ((Test-Path $obj) -and ((Get-Item $obj).LastWriteTimeUtc -ge $_.LastWriteTimeUtc)) {
        return
    }
    if ($_.Extension -eq ".c") {
        Write-Host "[CC ] $($_.Name)"
        & $Gcc @CFlags -c $_.FullName -o $obj
    } elseif ($_.Extension -eq ".cpp") {
        Write-Host "[CXX] $($_.Name)"
        & $Gxx @CxxFlags -c $_.FullName -o $obj
    } else {
        Write-Host "[AS ] $($_.Name)"
        & $Gcc -x assembler-with-cpp @AsFlags -c $_.FullName -o $obj
    }
    if ($LASTEXITCODE -ne 0) { throw "Failed compiling $($_.FullName)" }
}

$Elf = Join-Path $BuildDir "stream-hook.elf"
$Map = Join-Path $BuildDir "stream-hook.map"

Write-Host "[LD ] stream-hook.elf"
$LdFlags = @(
    "-specs=$Root\misc\specs\module.specs",
    "-g"
) + $Arch + @(
    "-Wl,-Map,$Map",
    "-nostartfiles"
)

Push-Location $BuildDir
try {
    & $Gxx @LdFlags @Objs -o $Elf
    if ($LASTEXITCODE -ne 0) { throw "Link failed" }
} finally {
    Pop-Location
}

Write-Host "[NSO] $Nso"
& $Elf2Nso $Elf $Nso
if ($LASTEXITCODE -ne 0) { throw "elf2nso failed" }

$size = (Get-Item $Nso).Length
Write-Host "Built OK: $Nso ($size bytes)" -ForegroundColor Green
