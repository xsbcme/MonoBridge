param(
    [Parameter(Mandatory = $true)][string]$InstallPrefix,
    [Parameter(Mandatory = $true)][string]$OutputDirectory
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$installedManaged = Join-Path (Resolve-Path -LiteralPath $InstallPrefix).Path 'share/monobridge/managed'
$installedCore = Join-Path $installedManaged 'MonoBridge.Hooks'
$sourceNames = @('HookCatalog.cs', 'HookSession.cs', 'Providers.cs', 'Bridge.cs')
$expectedNames = $sourceNames + @('MonoBridge.Hooks.csproj')
if (-not (Test-Path -LiteralPath $installedCore -PathType Container)) { throw 'Installed managed core is missing.' }
$unexpected = @(Get-ChildItem -LiteralPath $installedCore -Recurse -Force | Where-Object {
    $_.PSIsContainer -or $_.Name -notin $expectedNames
})
if ($unexpected.Count -ne 0) { throw "Unexpected installed core contents: $($unexpected.FullName -join ', ')" }
foreach ($name in $expectedNames) {
    if (-not (Test-Path -LiteralPath (Join-Path $installedCore $name) -PathType Leaf)) { throw "Missing installed core file: $name" }
}
if (Test-Path -LiteralPath (Join-Path $installedManaged 'MonoBridge.Hooks.RuntimeDetour')) {
    throw 'This check requires a default installation without the compatibility adapter.'
}
$output = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $output) { throw 'Choose a new output directory to exclude stale assemblies.' }
$compiler = @(
    (Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'),
    (Join-Path $env:WINDIR 'Microsoft.NET/Framework/v4.0.30319/csc.exe')
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $compiler) { throw 'The .NET Framework 4 C# compiler was not found.' }
$null = New-Item -ItemType Directory -Path $output
$compilerEnvironmentLib = [Environment]::GetEnvironmentVariable('LIB', 'Process')
try {
    [Environment]::SetEnvironmentVariable('LIB', $null, 'Process')
    $library = Join-Path $output 'MonoBridge.Hooks.dll'
    $installedSources = @($sourceNames | ForEach-Object { Join-Path $installedCore $_ })
    & $compiler /nologo /target:library /langversion:5 /warn:4 /warnaserror+ "/out:$library" @installedSources
    if ($LASTEXITCODE -ne 0) { throw "Installed core compilation failed ($LASTEXITCODE)." }
    $testExe = Join-Path $output 'MonoBridge.Hooks.Tests.exe'
    # The consumer fixture comes from the repository; every production source
    # and the only non-framework assembly reference come from the installation.
    & $compiler /nologo /target:exe /langversion:5 /warn:4 /warnaserror+ "/out:$testExe" "/reference:$library" `
        (Join-Path $repo 'managed/MonoBridge.Hooks.Tests/CoreTests.cs')
    if ($LASTEXITCODE -ne 0) { throw "Installed core consumer compilation failed ($LASTEXITCODE)." }
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "Installed core consumer failed ($LASTEXITCODE)." }
    Write-Output 'installed_managed_hook_core=passed external_packages=0'
} finally {
    [Environment]::SetEnvironmentVariable('LIB', $compilerEnvironmentLib, 'Process')
}
