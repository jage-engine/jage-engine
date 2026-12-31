# Removes from the user's PATH (HKCU\Environment) every entry ending in \.dotnet\tools whose folder no longer exists; sends no setting-change broadcast (manual 39).
# The .NET CLI's first run in each new DOTNET_CLI_HOME added one before the engine set DOTNET_ADD_GLOBAL_TOOLS_TO_PATH=0.
# Writes the value before and after into the folder -Out; -DryRun writes both and changes nothing; a new shell sees the change, a running program keeps its copy.
param([Parameter(Mandatory = $true)][string]$Out, [System.Management.Automation.SwitchParameter]$DryRun)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $true)
if ($null -eq $key) { Write-Output 'no HKCU\Environment key'; exit 1 }
$names = $key.GetValueNames()
if ($names -notcontains 'Path') { Write-Output 'the user has no Path value: nothing to clean'; exit 0 }
$kind = $key.GetValueKind('Path')
$before = [string]$key.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
Set-Content -LiteralPath (Join-Path $Out 'user-path-before.txt') -Value $before -Encoding UTF8
$kept = New-Object System.Collections.Generic.List[string]
$removed = 0
foreach ($entry in $before.Split(';')) {
    $trimmed = $entry.TrimEnd('\')
    if ($trimmed -match '\\\.dotnet\\tools$' -and -not (Test-Path -LiteralPath ([Environment]::ExpandEnvironmentVariables($trimmed)))) { $removed++; continue }
    $kept.Add($entry)
}
$after = if ($removed -gt 0) { [string]::Join(';', $kept) } else { $before }
Set-Content -LiteralPath (Join-Path $Out 'user-path-after.txt') -Value $after -Encoding UTF8
if (-not $DryRun.IsPresent -and $removed -gt 0) { $key.SetValue('Path', $after, $kind) }
$key.Close()
Write-Output ("user PATH: {0} entries removed, {1} kept, {2} to {3} characters{4}" -f $removed, $kept.Count, $before.Length, $after.Length, $(if ($DryRun.IsPresent) { ' (dry run, nothing written)' } else { '' }))
