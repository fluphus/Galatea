# Install/remove the UAC-free Arknights admin host scheduled task.
#
# The task runs `GalateaHostAdmin.exe --admin-broker` with RunLevel Highest in the
# current user's interactive session. The control panel then only needs to write
# %LOCALAPPDATA%\Galatea\admin-request.ini and `schtasks /Run`, so
# taking over a High-IL game no longer shows a UAC prompt every time.
#
# Usage:
#   pwsh -File install-admin-task.ps1              # install/update (self-elevates)
#   pwsh -File install-admin-task.ps1 -Uninstall   # remove
param(
    [switch]$Uninstall,
    [string]$ExePath = ''
)
$ErrorActionPreference = 'Stop'
$taskName = 'Galatea-AdminHost'

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $ps = (Get-Process -Id $PID).Path
    $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $PSCommandPath))
    if ($Uninstall) { $arguments += '-Uninstall' }
    if ($ExePath) { $arguments += @('-ExePath', ('"{0}"' -f $ExePath)) }
    $elevated = Start-Process -FilePath $ps -Verb RunAs -WindowStyle Hidden -Wait -PassThru -ArgumentList $arguments
    exit $elevated.ExitCode
}

function Get-GalateaAdminTask {
    # A failed query must not be mistaken for a successful uninstall.
    Get-ScheduledTask -TaskPath '\' -ErrorAction Stop |
        Where-Object { $_.TaskName -eq $taskName }
}

if ($Uninstall) {
    if (Get-GalateaAdminTask) {
        Unregister-ScheduledTask -TaskPath '\' -TaskName $taskName -Confirm:$false
    }
    if (Get-GalateaAdminTask) {
        Write-Error "Task still exists after removal: $taskName" -ErrorAction Continue
        exit 3
    }
    Write-Host "verified removal of scheduled task '$taskName'"
    exit 0
}

if (-not $ExePath) {
    $ExePath = Join-Path $env:LOCALAPPDATA 'Galatea\bin\GalateaHostAdmin.exe'
}
if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
    Write-Error "GalateaHostAdmin.exe not found: $ExePath" -ErrorAction Continue
    exit 2
}

$action = New-ScheduledTaskAction -Execute $ExePath -Argument '--admin-broker'
$runAs = '{0}\{1}' -f $env:USERDOMAIN, $env:USERNAME
$taskPrincipal = New-ScheduledTaskPrincipal -UserId $runAs -LogonType Interactive -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName $taskName -Action $action -Principal $taskPrincipal `
    -Settings $settings -Force | Out-Null
$installed = Get-GalateaAdminTask
if (-not $installed -or $installed.State -eq 'Disabled' -or
    $installed.Principal.RunLevel -ne 'Highest' -or @($installed.Actions).Count -ne 1 -or
    $installed.Actions[0].Execute -ne $ExePath -or $installed.Actions[0].Arguments -ne '--admin-broker') {
    Write-Error "Installed task verification failed: $taskName" -ErrorAction Continue
    exit 3
}
Write-Host "installed scheduled task '$taskName' -> $ExePath --admin-broker"
exit 0
