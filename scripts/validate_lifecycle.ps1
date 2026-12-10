param(
    [string]$BuildDirectory,
    [ValidateSet('Debug', 'Release')][string[]]$Configurations = @('Debug', 'Release'),
    [string]$MonoRuntimeDll,
    [string]$MonoConfigDirectory,
    [string]$MonoAssemblyPath
)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $BuildDirectory) { $BuildDirectory = Join-Path $repoRoot 'build/lifecycle-validation' }
$validationRoot = [IO.Path]::GetFullPath($BuildDirectory)
function Invoke-Native([string]$File, [string[]]$Arguments) {
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$File failed with exit code $LASTEXITCODE" }
}
function Build-And-Test([string]$Directory, [string[]]$ExtraOptions) {
    Invoke-Native cmake (@('-S', $repoRoot, '-B', $Directory,
        '-G', 'Visual Studio 17 2022', '-A', 'x64',
        '-DMONOBRIDGE_WARNINGS_AS_ERRORS=ON') + $ExtraOptions)
    foreach ($configuration in $Configurations) {
        Invoke-Native cmake @('--build', $Directory, '--config', $configuration, '--parallel', '4')
        Invoke-Native ctest @('--test-dir', $Directory, '-C', $configuration, '--output-on-failure')
    }
}
Build-And-Test (Join-Path $validationRoot 'default') @()
$withoutHooks = Join-Path $validationRoot 'no-hooks'
Build-And-Test $withoutHooks @('-DMONOBRIDGE_BUILD_HOOKS=OFF', '-DMONOBRIDGE_BUILD_NATIVE_HOOKS=OFF')
$installPrefix = Join-Path $validationRoot 'installed-no-hooks'
foreach ($configuration in $Configurations) {
    Invoke-Native cmake @('--install', $withoutHooks, '--config', $configuration, '--prefix', $installPrefix)
}
$consumerBuild = Join-Path $validationRoot 'consumer'
Invoke-Native cmake @('-S', (Join-Path $repoRoot 'tests/consumers/no_hooks'), '-B', $consumerBuild,
    '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DCMAKE_PREFIX_PATH=$installPrefix")
foreach ($configuration in $Configurations) {
    Invoke-Native cmake @('--build', $consumerBuild, '--config', $configuration, '--parallel', '4')
    Invoke-Native ctest @('--test-dir', $consumerBuild, '-C', $configuration, '--output-on-failure')
}
Invoke-Native cmake @('--build', (Join-Path $validationRoot 'default'), '--config', $Configurations[0],
    '--target', 'monobridge_managed_tests')
if ($MonoRuntimeDll -or $MonoConfigDirectory -or $MonoAssemblyPath) {
    if (-not $MonoRuntimeDll -or -not $MonoConfigDirectory -or -not $MonoAssemblyPath) {
        throw 'Real Mono validation requires runtime DLL, config directory and framework assembly path.'
    }
    $realMono = Join-Path $validationRoot 'real-mono'
    Invoke-Native cmake @('-S', $repoRoot, '-B', $realMono,
        '-G', 'Visual Studio 17 2022', '-A', 'x64',
        '-DMONOBRIDGE_BUILD_HOOKS=OFF', '-DMONOBRIDGE_BUILD_NATIVE_HOOKS=OFF',
        '-DMONOBRIDGE_WARNINGS_AS_ERRORS=ON',
        "-DMONOBRIDGE_MONO_RUNTIME_DLL=$MonoRuntimeDll",
        "-DMONOBRIDGE_MONO_CONFIG_DIR=$MonoConfigDirectory",
        "-DMONOBRIDGE_MONO_ASSEMBLY_PATH=$MonoAssemblyPath")
    foreach ($configuration in $Configurations) {
        Invoke-Native cmake @('--build', $realMono, '--config', $configuration,
            '--target', 'monobridge_mono_lifecycle_smoke', '--parallel', '4')
        Invoke-Native ctest @('--test-dir', $realMono, '-C', $configuration,
            '-R', '^monobridge.mono_lifecycle_smoke$', '--output-on-failure', '-V')
    }
}
Write-Host 'Lifecycle validation completed successfully.'
