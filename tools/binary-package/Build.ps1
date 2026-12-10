param(
    [Parameter(Mandatory = $true)][string]$Output,
    [string]$BuildDirectory = '',
    [switch]$RuntimeOnly
)
$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $BuildDirectory) {
    $buildName = if ($RuntimeOnly) { 'build\binary-package-runtime' } else { 'build\binary-package' }
    $BuildDirectory = Join-Path $source $buildName
}
$outputPath = [System.IO.Path]::GetFullPath($Output)
if (Test-Path -LiteralPath $outputPath) { throw "Output already exists: $outputPath" }
$stagingPath = $outputPath + '.staging-' + [Guid]::NewGuid().ToString('N')
function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit code $LASTEXITCODE" }
}
$configure = @('-S', $source, '-B', $BuildDirectory, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    '-DMONOBRIDGE_BINARY_PACKAGE=ON', '-DMONOBRIDGE_BUILD_MONO=ON', '-DMONOBRIDGE_BUILD_EXAMPLES=OFF', '-DMONOBRIDGE_BUILD_TESTS=OFF',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL')
if ($RuntimeOnly) {
    $configure += @('-DMONOBRIDGE_BUILD_HOOKS=OFF', '-DMONOBRIDGE_BUILD_NATIVE_HOOKS=OFF',
        '-DMONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT=OFF')
}
Invoke-Checked 'cmake' $configure
foreach ($configuration in @('Debug', 'Release')) {
    Invoke-Checked 'cmake' @('--build', $BuildDirectory, '--config', $configuration, '--parallel', '8')
    Invoke-Checked 'cmake' @('--install', $BuildDirectory, '--config', $configuration, '--prefix', $stagingPath)
}
foreach ($languageSuffix in @('.md', '.en.md')) {
    $readmeContent = [System.IO.File]::ReadAllText((Join-Path $PSScriptRoot ('README' + $languageSuffix)))
    $readmeContent = $readmeContent.Replace('](../../docs/', '](share/monobridge/docs/')
    $readmeContent = $readmeContent.Replace('](../../LICENSE)', '](LICENSE)')
    [System.IO.File]::WriteAllText((Join-Path $stagingPath ('README' + $languageSuffix)), $readmeContent, [System.Text.UTF8Encoding]::new($false))
}
Copy-Item -LiteralPath (Join-Path $source 'LICENSE') -Destination (Join-Path $stagingPath 'LICENSE')
# The manifest covers the complete installed public headers, libraries and CMake metadata.
$entries = @(Get-ChildItem -LiteralPath (Join-Path $stagingPath 'include'), (Join-Path $stagingPath 'lib') -File -Recurse |
    ForEach-Object {
        $relative = $_.FullName.Substring($stagingPath.Length + 1).Replace('\', '/')
        $hash = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        "$relative|$hash"
    } | Sort-Object)
$manifestContent = [string]::Join("`n", $entries)
$sha = [System.Security.Cryptography.SHA256]::Create()
try {
    $identityBytes = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($manifestContent))
    $identity = ([BitConverter]::ToString($identityBytes)).Replace('-', '').ToLowerInvariant()
} finally { $sha.Dispose() }
$manifestPath = Join-Path $stagingPath 'lib\cmake\MonoBridge\MonoBridgePackageManifest.cmake'
$manifestLines = @("set(MonoBridge_PACKAGE_ID `"$identity`")", 'set(MonoBridge_PACKAGE_FILES')
$manifestLines += $entries | ForEach-Object { "    `"$_`"" }
$manifestLines += ')'
[System.IO.File]::WriteAllLines($manifestPath, $manifestLines, [System.Text.UTF8Encoding]::new($false))
Move-Item -LiteralPath $stagingPath -Destination $outputPath
