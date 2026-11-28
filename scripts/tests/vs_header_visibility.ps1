param(
    [string]$RepositoryRoot = (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent),
    [string]$BuildDirectory
)
$ErrorActionPreference = 'Stop'
if (!$BuildDirectory) { $BuildDirectory = Join-Path $RepositoryRoot 'intermediate/Build/Editor' }

function FullPath([string]$Path, [string]$Base) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path $Base $Path))
}
function CheckHeaders([string]$Project, [string]$HeadersDirectory) {
    $projectFile = Join-Path $BuildDirectory $Project
    $projectDirectory = Split-Path $projectFile -Parent
    [xml]$projectXml = Get-Content -LiteralPath $projectFile -Raw -Encoding UTF8
    [xml]$filtersXml = Get-Content -LiteralPath ($projectFile + '.filters') -Raw -Encoding UTF8
    $headers = @{}
    foreach ($item in $projectXml.SelectNodes('//*[local-name()="ClInclude"]')) {
        $headers[(FullPath $item.Include $projectDirectory)] = $true
    }
    $filters = @{}
    foreach ($item in $filtersXml.SelectNodes('//*[local-name()="ClInclude"]')) {
        $filters[(FullPath $item.Include $projectDirectory)] = [string]$item.Filter
    }
    $expected = @(Get-ChildItem -LiteralPath (Join-Path $RepositoryRoot $HeadersDirectory) -Recurse -File |
        Where-Object Extension -In @('.h', '.hpp', '.hxx', '.inl', '.inc'))
    if (!$expected.Count) { throw "No header fixtures in $HeadersDirectory" }
    foreach ($header in $expected) {
        if (!$headers.ContainsKey($header.FullName)) { throw "$Project omits header $($header.FullName)" }
        if (!$filters.ContainsKey($header.FullName) -or $filters[$header.FullName] -notmatch '^Header Files(\\|$)') {
            throw "$Project does not group $($header.Name) under Header Files"
        }
    }
    Write-Output "PASS: $Project displays $($expected.Count) headers under Header Files"
}

CheckHeaders 'tinyengine.vcxproj' 'include'
CheckHeaders 'tinyengine_editor.vcxproj' 'editor'
CheckHeaders 'tinyengine_project_sdk.vcxproj' 'include/tinyengine/project_sdk'
CheckHeaders 'programs/project_tool/tinyengine_project_tool_services.vcxproj' 'programs/project_tool'
