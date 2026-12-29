# SPDX-License-Identifier: GPL-2.0-or-later
# Run the host test over the fixtures of make_fixtures.py.
param(
    [Parameter(Mandatory)][string]$Test,
    [Parameter(Mandatory)][string]$Fixtures,
    [int]$FuzzRounds = 2000,
    [int]$Seed = 1
)
$failed = 0
$passed = 0
function Invoke-Case([string[]]$arguments) {
    $global:LASTEXITCODE = 1    # not that of the case before, if this one cannot be started
    $text = (& $Test @arguments 2>&1 | ForEach-Object { "$_" }) -join "`n"
    $ok = $LASTEXITCODE -eq 0
    if ($ok) { $script:passed++ } else { $script:failed++ }
    '{0} {1}: {2}' -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), ($arguments -join ' ').Replace($Fixtures, '.'), $text
}
$lines = @(Get-Content "$Fixtures\list.txt" -ErrorAction SilentlyContinue | Where-Object { $_.Trim() })
if (-not $lines) { 'FAIL: no fixtures: list.txt is missing or empty'; exit 1 }
foreach ($line in $lines) {
    $kind, $name, $rest = $line -split ' ', 3
    $image = "$Fixtures\$name"
    if ($kind -eq 'fail') { Invoke-Case @('fail', $image, $rest); continue }
    $format = if ($rest) { @('-f', $rest) } else { @() }
    Invoke-Case ($format + @('check', $image, "$image.ref"))
    if (-not $rest) {
        Invoke-Case @('oom', $image)
        if ($FuzzRounds) { Invoke-Case @('fuzz', $image, "$FuzzRounds", "$Seed") }
    }
}
"$passed passed, $failed failed"
exit [int]($failed -ne 0 -or $passed -eq 0)
