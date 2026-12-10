param(
    [Parameter(Mandatory = $true)][string]$WorkDirectory,
    [string]$Tag = ''
)
$ErrorActionPreference = 'Stop'
$source = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$cmake = [System.IO.File]::ReadAllText((Join-Path $source 'CMakeLists.txt'))
if ($cmake -notmatch 'project\(MonoBridge VERSION ([0-9]+\.[0-9]+\.[0-9]+)') {
    throw 'Cannot read the project version'
}
$version = $Matches[1]
if ($Tag -and ($Tag -cnotmatch '^v([0-9]+\.[0-9]+\.[0-9]+)(-[0-9A-Za-z]+(?:[.-][0-9A-Za-z]+)*)?$' -or $Matches[1] -cne $version)) {
    throw "Release tag must match the CMake version v$version (an optional prerelease suffix is allowed)"
}
$work = [System.IO.Path]::GetFullPath($WorkDirectory)
if ($work -eq $source -or $work.StartsWith($source + [System.IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Use an external work directory so the consumer cannot fall back to source files'
}
if (Test-Path -LiteralPath $work) { throw 'WorkDirectory must not exist; use a fresh path' }
New-Item -ItemType Directory -Path $work | Out-Null
function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE" }
}
Start-Transcript -LiteralPath (Join-Path $work 'build.log') | Out-Null
try {
    $commit = (& git -C $source rev-parse HEAD).Trim()
    if ($LASTEXITCODE -ne 0 -or $commit -notmatch '^[a-f0-9]{40}$') { throw 'Cannot read the source commit' }
    $contractBuild = Join-Path $work 'contract-build'
    $configure = @('-S', $source, '-B', $contractBuild, '-G', 'Visual Studio 17 2022', '-A', 'x64',
        '-DBUILD_TESTING=ON', '-DMONOBRIDGE_BUILD_TESTS=ON', '-DMONOBRIDGE_BUILD_EXAMPLES=ON',
        '-DMONOBRIDGE_WARNINGS_AS_ERRORS=ON', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL')
    if ($cmake.Contains('MONOBRIDGE_BUILD_HOOKS')) {
        $configure += @('-DMONOBRIDGE_BUILD_HOOKS=OFF', '-DMONOBRIDGE_BUILD_NATIVE_HOOKS=OFF',
            '-DMONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT=OFF')
    }
    Invoke-Checked 'cmake' $configure
    foreach ($configuration in @('Debug', 'Release')) {
        Invoke-Checked 'cmake' @('--build', $contractBuild, '--config', $configuration, '--parallel', '8')
        Invoke-Checked 'ctest' @('--test-dir', $contractBuild, '-C', $configuration, '--output-on-failure',
            '--no-tests=error', '--output-junit', (Join-Path $work "$configuration-contract-results.xml"))
    }
    $managedScript = Join-Path $source 'scripts/build_managed_tests.cmd'
    Invoke-Checked $env:ComSpec @('/d', '/c', ('"' + $managedScript + '"'))

    $releaseVersion = if ($Tag) { $Tag.Substring(1) } else { $version }
    $packageName = "MonoBridge-$releaseVersion-windows-x64-msvc2022-md"
    $package = Join-Path $work "package/$packageName"
    $packageScript = Join-Path $source 'tools/binary-package/Build.ps1'
    $parameters = @{ Output = $package; BuildDirectory = (Join-Path $work 'sdk-build') }
    if ((Get-Command $packageScript).Parameters.ContainsKey('RuntimeOnly')) { $parameters.RuntimeOnly = $true }
    & $packageScript @parameters
    if ($LASTEXITCODE -ne 0) { throw 'SDK packaging failed' }
    if ((Get-FileHash -LiteralPath (Join-Path $package 'LICENSE')).Hash -cne
        (Get-FileHash -LiteralPath (Join-Path $source 'LICENSE')).Hash) { throw 'SDK license mismatch' }
    Invoke-Checked 'python' @('-B', (Join-Path $source 'scripts/verify_docs.py'), $package)

    $artifacts = Join-Path $work 'artifacts'
    New-Item -ItemType Directory -Path $artifacts | Out-Null
    $metadata = [ordered]@{
        schema = 1; product = 'MonoBridge'; version = $version; tag = $Tag; commit = $commit
        platform = 'windows-x64'; toolset = 'MSVC 2022'; license = 'MIT'; profile = 'runtime'
        configurations = @{ Debug = '/MDd'; Release = '/MD' }
        mono_runtime_included = $false; optional_hooks_included = $false
    }
    $metadataJson = $metadata | ConvertTo-Json -Depth 4
    [System.IO.File]::WriteAllText((Join-Path $package 'release-info.json'), $metadataJson, [System.Text.UTF8Encoding]::new($false))
    [System.IO.File]::WriteAllText((Join-Path $artifacts 'release-info.json'), $metadataJson, [System.Text.UTF8Encoding]::new($false))
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = Join-Path $artifacts "$packageName.zip"
    [System.IO.Compression.ZipFile]::CreateFromDirectory($package, $archive,
        [System.IO.Compression.CompressionLevel]::Optimal, $true)
    $extracted = Join-Path $work 'extracted'
    [System.IO.Compression.ZipFile]::ExtractToDirectory($archive, $extracted)
    $extractedPackage = Join-Path $extracted $packageName
    $consumerBuild = Join-Path $work 'consumer-build'
    Invoke-Checked 'cmake' @('-S', (Join-Path $source 'tests/ci-consumer'), '-B', $consumerBuild,
        '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DCMAKE_PREFIX_PATH=$extractedPackage",
        '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL')
    foreach ($configuration in @('Debug', 'Release')) {
        Invoke-Checked 'cmake' @('--build', $consumerBuild, '--config', $configuration, '--parallel', '8')
        Invoke-Checked 'ctest' @('--test-dir', $consumerBuild, '-C', $configuration, '--output-on-failure',
            '--no-tests=error', '--output-junit', (Join-Path $work "$configuration-consumer-results.xml"))
    }
    $sums = foreach ($file in @($archive, (Join-Path $artifacts 'release-info.json'))) {
        (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant() + '  ' + [System.IO.Path]::GetFileName($file)
    }
    [System.IO.File]::WriteAllLines((Join-Path $artifacts 'SHA256SUMS.txt'), $sums, [System.Text.UTF8Encoding]::new($false))
    Write-Output "Validated SDK: $archive"
} finally {
    Stop-Transcript | Out-Null
}
