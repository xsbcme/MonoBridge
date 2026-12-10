param(
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$NuGetExecutable = "",
    [switch]$IncludeRuntimeDetour
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$managed = Join-Path $repo 'managed/MonoBridge.Hooks'
$tests = Join-Path $repo 'managed/MonoBridge.Hooks.Tests'
$output = [IO.Path]::GetFullPath($OutputDirectory)
$coreOutput = Join-Path $output 'core'
$null = New-Item -ItemType Directory -Force -Path $coreOutput
$compiler = @(
    (Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'),
    (Join-Path $env:WINDIR 'Microsoft.NET/Framework/v4.0.30319/csc.exe')
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $compiler) { throw 'The .NET Framework 4 C# compiler was not found.' }
function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed ($LASTEXITCODE)." }
}
$compilerEnvironmentLib = [Environment]::GetEnvironmentVariable('LIB', 'Process')
try {
    [Environment]::SetEnvironmentVariable('LIB', $null, 'Process')
    $library = Join-Path $coreOutput 'MonoBridge.Hooks.dll'
    $librarySources = @('HookCatalog.cs', 'HookSession.cs', 'Providers.cs', 'Bridge.cs') |
        ForEach-Object { Join-Path $managed $_ }
    Invoke-Checked $compiler (@('/nologo', '/target:library', '/langversion:5', '/warn:4', '/warnaserror+', "/out:$library") + $librarySources)
    $testExe = Join-Path $coreOutput 'MonoBridge.Hooks.Tests.exe'
    Invoke-Checked $compiler @('/nologo', '/target:exe', '/langversion:5', '/warn:4', '/warnaserror+',
        "/out:$testExe", "/reference:$library", (Join-Path $tests 'CoreTests.cs'))
    Write-Output "managed_hook_core_tests_built=$testExe"
    if ($IncludeRuntimeDetour) {
        # Compatibility adapter only. The core branch above never discovers NuGet,
        # restores packages, copies engine DLLs or references this assembly.
        if ([string]::IsNullOrWhiteSpace($NuGetExecutable)) {
            $nugetCommand = Get-Command nuget.exe, nuget -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $nugetCommand) { throw 'NuGet is required only for the optional RuntimeDetour adapter.' }
            $NuGetExecutable = $nugetCommand.Source
        }
        $NuGetExecutable = (Resolve-Path -LiteralPath $NuGetExecutable).Path
        $compatOutput = Join-Path $output 'runtime-detour'
        $null = New-Item -ItemType Directory -Force -Path $compatOutput
        $packages = Join-Path $compatOutput 'packages'
        $adapter = Join-Path $repo 'managed/MonoBridge.Hooks.RuntimeDetour'
        Invoke-Checked $NuGetExecutable @('restore', (Join-Path $adapter 'MonoBridge.Hooks.RuntimeDetour.csproj'),
            '-PackagesDirectory', $packages, '-NonInteractive')
        $detourDll = Join-Path $packages 'MonoMod.RuntimeDetour.25.3.6/lib/net452/MonoMod.RuntimeDetour.dll'
        if (-not (Test-Path -LiteralPath $detourDll)) { throw 'The optional RuntimeDetour assembly is missing.' }
        $adapterLibrary = Join-Path $compatOutput 'MonoBridge.Hooks.RuntimeDetour.dll'
        Invoke-Checked $compiler @('/nologo', '/target:library', '/langversion:5', "/out:$adapterLibrary",
            "/reference:$library", "/reference:$detourDll", (Join-Path $adapter 'RuntimeDetourProvider.cs'))
        $compatExe = Join-Path $compatOutput 'MonoBridge.Hooks.RuntimeDetour.Tests.exe'
        Invoke-Checked $compiler @('/nologo', '/target:exe', '/langversion:5', "/out:$compatExe",
            "/reference:$library", "/reference:$adapterLibrary", (Join-Path $tests 'HookTests.cs'))
        Copy-Item -LiteralPath $library -Destination $compatOutput -Force
        foreach ($package in Get-ChildItem -LiteralPath $packages -Directory) {
            $lib = Join-Path $package.FullName 'lib'
            if (-not (Test-Path -LiteralPath $lib)) { continue }
            $framework = @('net452', 'net461', 'net40', 'net35') |
                Where-Object { Test-Path -LiteralPath (Join-Path $lib $_) } | Select-Object -First 1
            if (-not $framework) { continue }
            Get-ChildItem -LiteralPath (Join-Path $lib $framework) -File -Filter '*.dll' |
                ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $compatOutput -Force }
        }
        Write-Output "managed_hook_compat_tests_built=$compatExe"
    }
} finally {
    [Environment]::SetEnvironmentVariable('LIB', $compilerEnvironmentLib, 'Process')
}
