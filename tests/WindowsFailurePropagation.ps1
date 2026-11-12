$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$testRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('minebackup-failure-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $testRoot | Out-Null
try {
    foreach ($failure in @('cmake -E false', "throw 'expected test failure'")) {
        $marker = Join-Path $testRoot 'unexpected-success'
        $script = Join-Path $testRoot 'failure.ps1'
        $escapedMarker = $marker.Replace("'", "''")
        @"
`$ErrorActionPreference = 'Stop'
`$PSNativeCommandUseErrorActionPreference = `$true
$failure
Set-Content -LiteralPath '$escapedMarker' -Value 'must not execute'
cmake -E true
"@ | Set-Content -LiteralPath $script -Encoding utf8
        # The nested process is deliberately expected to fail.
        $PSNativeCommandUseErrorActionPreference = $false
        & (Join-Path $PSHOME 'pwsh.exe') -NoProfile -File $script *> $null
        $childExit = $LASTEXITCODE
        $PSNativeCommandUseErrorActionPreference = $true
        if ($childExit -eq 0 -or (Test-Path -LiteralPath $marker)) {
            throw 'A native or script failure was swallowed by a later successful command.'
        }
    }
    $global:LASTEXITCODE = 0
    Write-Host 'Verified native and script failures stop candidate processing.'
}
finally {
    $resolvedRoot = [System.IO.Path]::GetFullPath($testRoot)
    $expectedBase = [System.IO.Path]::GetFullPath([System.IO.Path]::GetTempPath())
    if (-not $resolvedRoot.StartsWith($expectedBase, [System.StringComparison]::OrdinalIgnoreCase) -or
        [System.IO.Path]::GetFileName($resolvedRoot) -notlike 'minebackup-failure-*') {
        throw 'Refusing unsafe failure-test cleanup.'
    }
    Remove-Item -LiteralPath $resolvedRoot -Recurse -Force
}
