param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Debug",
    [switch]$Run,
    [switch]$NoKill,
    [switch]$SkipDll
)

$ErrorActionPreference = "Stop"
$RootDir = $PSScriptRoot
$DllBat = Join-Path $RootDir "build-dll.bat"
$Csproj = Join-Path $RootDir "mono\MonoCamCaptureFor3D.csproj"
$ProcessName = "TwinCamCaptureFor3D_Mono"

if (-not $NoKill) {
    Get-Process -Name $ProcessName -ErrorAction SilentlyContinue | Stop-Process -Force
}

if (-not $SkipDll) {
    & $DllBat $Configuration
    if ($LASTEXITCODE -ne 0) {
        throw "DLL build failed with exit code $LASTEXITCODE"
    }
}

if ($Run) {
    dotnet run --project $Csproj -c $Configuration
} else {
    dotnet build $Csproj -c $Configuration
}

if ($LASTEXITCODE -ne 0) {
    throw ".NET build failed with exit code $LASTEXITCODE"
}