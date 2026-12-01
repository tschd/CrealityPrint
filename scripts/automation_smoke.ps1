# creality-mcp automation API: smoke test of the fork build (plan #8, tasks 3 and 4).
# Runs on the Windows build host. It restarts the fork, calls each route with curl.exe,
# and prints PASS or FAIL for each case and one count line. It never prints and never
# sends anything to a printer: it loads, slices and exports to a file in the job root.
#
#   automation_smoke.ps1             all cases (the config has "automation_api": true)
#   automation_smoke.ps1 -SwitchOff  only "switch off -> 404" (the config has it false)
#
# The fork starts through the scheduled task CrealityForkLook (TS's desktop session):
# a program started over SSH runs in session 0, where no one sees it.
param([switch]$SwitchOff)

$ErrorActionPreference = 'Stop'
$repo    = 'C:\Users\tschd\repos\CrealityPrint'
$exe     = "$repo\build\OrcaSlicer\CrealityPrint.exe"
$datadir = "$env:LOCALAPPDATA\creality-mcp\datadir"
$jobs    = "$env:LOCALAPPDATA\creality-mcp\jobs\smoke"
$here    = Split-Path -Parent $MyInvocation.MyCommand.Path
$work    = "$env:TEMP\creality-smoke"
New-Item -ItemType Directory -Force $work, $jobs | Out-Null

$script:pass = 0
$script:fail = 0
function Check([string]$name, [bool]$ok, [string]$detail = '') {
  if ($ok) { $script:pass++; "PASS $name" } else { $script:fail++; "FAIL $name $detail" }
}

# ---- the fork process ---------------------------------------------------------------

function Fork-Process { Get-Process CrealityPrint -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$repo*" } | Select-Object -First 1 }
function Session-File { Get-ChildItem $datadir -Recurse -Filter automation.json -ErrorAction SilentlyContinue | Select-Object -First 1 }
function Read-Session { $f = Session-File; if ($f) { Get-Content $f.FullName -Raw | ConvertFrom-Json } else { $null } }

# Runs a PowerShell script file in TS's desktop session through the scheduled task.
function Run-Interactive([string]$file) {
  $act = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$file`""
  Set-ScheduledTask -TaskName 'CrealityForkLook' -Action $act | Out-Null
  Start-ScheduledTask -TaskName 'CrealityForkLook'
}

# A hard stop with models on the plate leaves a backup, and the next start opens a
# restore dialog: remove the backup folders of the stopped pid (spike 2026-11-30).
function Clear-Backup([int]$id) {
  Get-ChildItem "$env:LOCALAPPDATA\Temp\crealityprint_model" -Directory -Recurse -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -like "*#$id#*" } | ForEach-Object { Remove-Item $_.FullName -Recurse -Force }
}

function Stop-Fork {
  $p = Fork-Process
  if (-not $p) { return }
  Stop-Process -Id $p.Id -Force
  $p.WaitForExit(30000) | Out-Null
  Clear-Backup $p.Id
}

# Starts the fork and waits for its session file with a new pid.
function Start-Fork {
  $start = "$work\start.ps1"
  "Start-Process -FilePath '$exe' -ArgumentList '--datadir', '`"$datadir`"' -WorkingDirectory '$(Split-Path $exe)'" | Set-Content $start
  Run-Interactive $start
  for ($t = 0; $t -lt 180; $t += 3) {
    Start-Sleep 3
    $p = Fork-Process
    $s = Read-Session
    if ($p -and $s -and $s.pid -eq $p.Id) {
      $script:port = $s.port
      # The window builds its tabs after the HTTP server starts, and a start can
      # show a dialog for a while: wait for a ready snapshot with no dialog.
      for ($u = 0; $u -lt 180; $u += 2) {
        $r = Call GET status '' $s.token
        $st = $null; try { $st = $r.body | ConvertFrom-Json } catch {}
        if ($r.code -eq 200 -and $st.ready -and $st.busy -ne 'modal') { "start: ready with no dialog after ${u} s"; return $s }
        Start-Sleep 2
      }
      "start: still busy=$($st.busy) after 180 s; windows: $(Window-Titles)"
      return $s
    }
  }
  throw 'The fork did not start in 180 s.'
}

# The visible windows of the fork, read in TS's desktop session (SSH runs in session 0).
function Window-Titles {
  $list = "$work\titles.txt"
  $ps = "$work\titles.ps1"
  Remove-Item $list -ErrorAction SilentlyContinue
  @'
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices; using System.Collections.Generic;
public class W {
  public delegate bool P(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(P p, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  public static List<string> List(uint want) {
    var r = new List<string>();
    EnumWindows((h, l) => { uint pid; GetWindowThreadProcessId(h, out pid);
      if (pid == want && IsWindowVisible(h)) { var s = new StringBuilder(512); GetWindowText(h, s, 512); r.Add("'" + s.ToString() + "'"); }
      return true; }, IntPtr.Zero);
    return r;
  }
}
"@
'@ + "`n" + "`$p = Get-Process CrealityPrint -ErrorAction SilentlyContinue | Where-Object { `$_.Path -like '$repo*' } | Select-Object -First 1`n" +
    "if (`$p) { ([W]::List([uint32]`$p.Id) -join ', ') | Set-Content '$list' } else { 'none' | Set-Content '$list' }" | Set-Content $ps
  Run-Interactive $ps
  for ($t = 0; $t -lt 20 -and -not (Test-Path $list); $t++) { Start-Sleep 1 }
  if (Test-Path $list) { Get-Content $list -Raw } else { '(no answer)' }
}

# Asks the window to close in TS's desktop session (a clean exit), and waits.
function Close-Fork {
  $close = "$work\close.ps1"
  "Get-Process CrealityPrint -ErrorAction SilentlyContinue | Where-Object { `$_.Path -like '$repo*' } | ForEach-Object { `$_.CloseMainWindow() | Out-Null }" | Set-Content $close
  Run-Interactive $close
  for ($t = 0; $t -lt 90; $t += 2) { Start-Sleep 2; if (-not (Fork-Process)) { "close: exit after ${t} s"; return $true } }
  "close: still running after 90 s; windows: $(Window-Titles)"
  return $false
}

# ---- HTTP ---------------------------------------------------------------------------

$script:port = 0
# Returns @{code; body}. $headers is a list of extra curl arguments.
function Call([string]$method, [string]$route, [string]$body = '', [string]$token = $script:token, [string[]]$extra = @()) {
  $url = "http://127.0.0.1:$($script:port)/automation/v1/$route"
  $a = @('-s', '-m', '45', '-w', "`n%{http_code}", '-X', $method)
  if ($token) { $a += @('-H', "Authorization: Bearer $token") }
  if ($method -eq 'POST' -and -not ($extra -contains '--no-body')) {
    $bf = "$work\body.json"
    [System.IO.File]::WriteAllText($bf, $body, (New-Object System.Text.UTF8Encoding($false)))
    $a += @('-H', 'Content-Type: application/json', '--data-binary', "@$bf")
  }
  $a += ($extra | Where-Object { $_ -ne '--no-body' })
  $a += $url
  $out = (& curl.exe @a 2>&1 | Out-String).TrimEnd()
  $i = $out.LastIndexOf("`n")
  if ($i -lt 0) { return @{ code = [int]$out; body = '' } }
  return @{ code = [int]$out.Substring($i + 1); body = $out.Substring(0, $i) }
}
function J([string]$s) { $s.Replace('\', '\\') }
function Field($r, [string]$name) { try { ($r.body | ConvertFrom-Json).$name } catch { $null } }
function ErrorCode($r) { try { ($r.body | ConvertFrom-Json).error.code } catch { '' } }

# Polls GET /slice or /export until the state is not running.
function Wait-Job([string]$route, [int]$seconds) {
  for ($t = 0; $t -lt $seconds; $t += 2) {
    $r = Call GET $route
    $state = Field $r 'state'
    if ($state -ne 'running') { return $r }
    Start-Sleep 2
  }
  return $r
}

# ---- switch off ---------------------------------------------------------------------

if ($SwitchOff) {
  Stop-Fork
  $start = "$work\start.ps1"
  "Start-Process -FilePath '$exe' -ArgumentList '--datadir', '`"$datadir`"' -WorkingDirectory '$(Split-Path $exe)'" | Set-Content $start
  Run-Interactive $start
  $p = $null
  for ($t = 0; $t -lt 120 -and -not $p; $t += 3) { Start-Sleep 3; $p = Fork-Process }
  $l = $null
  for ($t = 0; $t -lt 60 -and -not $l; $t += 3) {
    Start-Sleep 3
    $l = Get-NetTCPConnection -State Listen -OwningProcess $p.Id -ErrorAction SilentlyContinue |
      Where-Object { $_.LocalPort -ge 13666 -and $_.LocalPort -le 13686 } | Select-Object -First 1
  }
  Check 'switch off: no session file' (-not (Session-File))
  $script:port = $l.LocalPort
  $r = Call GET status '' 'x'
  Check 'switch off: GET status -> 404' ($r.code -eq 404) "got $($r.code)"
  Stop-Fork
  "PASS $($script:pass) FAIL $($script:fail)"
  exit ([int]($script:fail -ne 0))
}

# ---- task 3: auth, session file, status -----------------------------------------------

Stop-Fork
$s1 = Start-Fork
$s1 | Where-Object { $_ -is [string] }
$s1 = @($s1)[-1]
$script:port  = $s1.port
$script:token = $s1.token
"fork pid $($s1.pid) port $($s1.port) version $($s1.version)"

$r = Call GET status '' ''
Check 'no token -> 401' ($r.code -eq 401) "got $($r.code)"
$r = Call GET status '' 'wrong'
Check 'wrong token -> 401' ($r.code -eq 401) "got $($r.code)"
$r = Call GET status '' $script:token @('-H', 'Origin: http://evil.example')
Check 'Origin header -> 403' ($r.code -eq 403) "got $($r.code)"
$big = "$work\big.json"
[System.IO.File]::WriteAllText($big, '{"a":"' + ('x' * (1024 * 1024 + 16)) + '"}', (New-Object System.Text.UTF8Encoding($false)))
$r = Call POST models '' $script:token @('--no-body', '-H', 'Content-Type: application/json', '--data-binary', "@$big")
Check 'body above 1 MB -> 413' ($r.code -eq 413) "got $($r.code)"
$r = Call POST models '' $script:token @('--no-body', '-H', 'Content-Type: application/json', '-H', 'Transfer-Encoding: chunked', '-d', '{}')
Check 'POST with no length -> 411' ($r.code -eq 411) "got $($r.code)"
$r = Call GET nothing
Check 'unknown route -> 404' ($r.code -eq 404) "got $($r.code)"
$r = Call GET status
$st = $null; try { $st = $r.body | ConvertFrom-Json } catch {}
$fields = 'app_version', 'project', 'dirty', 'busy', 'presets', 'plates', 'slice', 'export', 'override_error'
$missing = @($fields | Where-Object { -not ($st.PSObject.Properties.Name -contains $_) })
Check 'GET status -> 200 with each field' ($r.code -eq 200 -and $missing.Count -eq 0) "got $($r.code), missing: $($missing -join ',')"

# Clean exit, new token, no token in a log.
$closeOut = @(Close-Fork)
$closeOut | Where-Object { $_ -is [string] }
$closed = [bool]($closeOut[-1])
Check 'clean exit closes the fork' $closed
Check 'after a clean exit automation.json does not exist' (-not (Session-File))
if (-not $closed) { Stop-Fork }
$s2 = Start-Fork
$s2 | Where-Object { $_ -is [string] }
$s2 = @($s2)[-1]
$script:port  = $s2.port
$script:token = $s2.token
Check 'the token of the second start differs' ($s2.token -ne $s1.token)
$logs = Get-ChildItem $datadir -Recurse -Filter '*.log*' -ErrorAction SilentlyContinue
$leak = @($logs | Select-String -SimpleMatch -Pattern $s1.token, $s2.token -List)
Check 'no log file contains a token' ($leak.Count -eq 0) "$($leak.Count) files"

# ---- task 4: the action routes --------------------------------------------------------

Copy-Item "$here\automation_smoke_cube.stl" "$jobs\cube.stl" -Force -ErrorAction SilentlyContinue
if (-not (Test-Path "$jobs\cube.stl")) { throw "No test cube: put cube.stl in $jobs" }
$printer = 'Creality K2 Plus 0.4 nozzle'
$process = '0.20mm Standard @Creality K2 Plus 0.4 nozzle'
$filament = 'CR-PETG @Creality K2 Plus 0.4 nozzle'

$r = Call POST presets ('{"printer":"' + $printer + '","process":"' + $process + '","filaments":["' + $filament + '"]}')
Check 'presets K2 Plus + 0.20mm Standard -> 200' ($r.code -eq 200 -and (Field $r 'process') -eq $process) "got $($r.code) $($r.body)"
$r = Call POST presets '{"process":"0.16mm Optimal @Creality K2 Plus 0.4 nozzle"}'
$close = $null; try { $close = ($r.body | ConvertFrom-Json).error.close_matches } catch {}
Check 'unknown preset -> 404 with close matches' ($r.code -eq 404 -and @($close).Count -gt 0) "got $($r.code) $($r.body)"
$r = Call GET status
Check 'unknown preset changes nothing' ((($r.body | ConvertFrom-Json).presets.process) -eq $process) $r.body

$r = Call POST models ('{"paths":["' + (J "$jobs\cube.stl") + '"]}')
Check 'models cube -> 200' ($r.code -eq 200 -and $r.body -match 'cube') "got $($r.code) $($r.body)"

$r = Call POST overrides '{"layer_height":0.28}'
Check 'overrides layer_height 0.28 -> 200' ($r.code -eq 200 -and $r.body -match 'layer_height') "got $($r.code) $($r.body)"
Start-Sleep 2
$r = Call POST overrides '{"post_process":"x"}'
Check 'refused key -> 400' ($r.code -eq 400 -and (ErrorCode $r) -eq 'refused_key') "got $($r.code) $($r.body)"
$r = Call POST overrides '{"no_such_key":1}'
Check 'unknown key -> 400' ($r.code -eq 400 -and (ErrorCode $r) -eq 'unknown_key') "got $($r.code) $($r.body)"
$r = Call POST overrides '{"wall_loops":"2;3"}'
Check 'value with ; -> 400' ($r.code -eq 400 -and (ErrorCode $r) -eq 'bad_value') "got $($r.code) $($r.body)"
$r = Call POST presets ('{"process":"' + $process + '"}')
Check 'presets after an override -> 409 unsaved_preset' ($r.code -eq 409 -and (ErrorCode $r) -eq 'unsaved_preset') "got $($r.code) $($r.body)"
$r = Call POST models ('{"paths":["' + (J "$jobs\cube.stl") + '"],"new_project":true}')
Check 'new_project on a dirty project -> 409 unsaved_changes' ($r.code -eq 409 -and (ErrorCode $r) -eq 'unsaved_changes') "got $($r.code) $($r.body)"

$r = Call POST slice '{"plate":0}'
$r2 = Call POST slice '{"plate":0}'
Check 'slice -> 200 started' ($r.code -eq 200) "got $($r.code) $($r.body)"
Check 'POST while a slice runs -> 409 busy' ($r2.code -eq 409 -and (ErrorCode $r2) -eq 'busy') "got $($r2.code) $($r2.body)"
$r = Wait-Job slice 300
Check 'slice ends in state done' ((Field $r 'state') -eq 'done') $r.body

$out = "$jobs\cube.gcode"
Remove-Item $out -ErrorAction SilentlyContinue
$r = Call POST export ('{"plate":0,"path":"' + (J $out) + '"}')
Check 'export -> 200 started' ($r.code -eq 200) "got $($r.code) $($r.body)"
$r = Wait-Job export 150
Check 'export ends in state done' ((Field $r 'state') -eq 'done') $r.body
Check 'the G-code file exists and is not empty' ((Test-Path $out) -and (Get-Item $out).Length -gt 0)
$fid = Select-String -Path $out -Pattern '^; filament_settings_id = ' -List
Check 'the G-code uses the selected filament' ($fid -and $fid.Line -match [regex]::Escape($filament)) "$($fid.Line)"
$before = (Get-Item $out).LastWriteTimeUtc
Start-Sleep 1
$r = Call POST export ('{"plate":0,"path":"' + (J $out) + '"}')
$r = Wait-Job export 150
Check 'export over an old file ends in state done with a new file' ((Field $r 'state') -eq 'done' -and (Get-Item $out).LastWriteTimeUtc -gt $before) $r.body

# Paths
$bad = [ordered]@{
  'path with ..'          = "$jobs\..\..\..\..\..\Windows\win.ini"
  'UNC path'              = '\\127.0.0.1\share\x.stl'
  '\\?\ path'             = '\\?\C:\Windows\win.ini'
  'path outside the root' = 'C:\Windows\win.ini'
}
foreach ($k in $bad.Keys) {
  $r = Call POST models ('{"paths":["' + (J $bad[$k]) + '"]}')
  Check "$k -> 400" ($r.code -eq 400) "got $($r.code) $($r.body)"
}
# The name is refused before any file-system call: no SMB contact (.invalid does not resolve).
Set-Content "$jobs\unc-mtl.obj" "mtllib \\automation-smoke.invalid\x\a.mtl`nv 0 0 0`nv 1 0 0`nv 0 1 0`nf 1 2 3"
$r = Call POST models ('{"paths":["' + (J "$jobs\unc-mtl.obj") + '"]}')
Check 'OBJ with a UNC mtllib -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
Set-Content "$jobs\cr-mtl.obj" -NoNewline "v 0 0 0`rv 1 0 0`rmtllib \\automation-smoke.invalid\x\a.mtl`rv 0 1 0`rf 1 2 3`r"
$r = Call POST models ('{"paths":["' + (J "$jobs\cr-mtl.obj") + '"]}')
Check 'OBJ with CR line ends and a UNC mtllib -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
Set-Content "$jobs\unc-tex.mtl" "newmtl m`nmap_Kd \\automation-smoke.invalid\x\t.png"
Set-Content "$jobs\unc-tex.obj" "mtllib unc-tex.mtl`nusemtl m`nv 0 0 0`nv 1 0 0`nv 0 1 0`nf 1 2 3"
$r = Call POST models ('{"paths":["' + (J "$jobs\unc-tex.obj") + '"]}')
Check 'OBJ with a UNC map_Kd texture -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
cmd /c mklink /J "$jobs\link" C:\Windows | Out-Null
$r = Call POST models ('{"paths":["' + (J "$jobs\link\win.ini") + '"]}')
cmd /c rmdir "$jobs\link"
Check 'path through a junction -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
$r = Call POST export ('{"plate":0,"path":"' + (J "$jobs\cube.txt") + '"}')
Check 'export with .txt -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
$r = Call POST export ('{"plate":0,"path":"' + (J "$jobs\no-such-folder\cube.gcode") + '"}')
Check 'export into a missing folder -> 400' ($r.code -eq 400) "got $($r.code) $($r.body)"
$pp = "$jobs\box-pp.3mf"
if (Test-Path "$here\automation_smoke_box_pp.3mf") { Copy-Item "$here\automation_smoke_box_pp.3mf" $pp -Force }
if (Test-Path $pp) {
  $r = Call POST models ('{"paths":["' + (J $pp) + '"]}')
  Check '3MF with post_process -> 400' ($r.code -eq 400 -and (ErrorCode $r) -eq 'post_process') "got $($r.code) $($r.body)"
} else { Check '3MF with post_process -> 400' $false "no $pp" }

foreach ($c in @(
    @('case_entry', '3MF with the project config under another case -> 400'),
    @('two_projects', '3MF with two project configs -> 400'),
    @('xml_ref', '3MF with post_process in an XML config as a char ref -> 400'))) {
  $f = "$jobs\box-$($c[0]).3mf"
  Copy-Item "$here\automation_smoke_$($c[0]).3mf" $f -Force
  $r = Call POST models ('{"paths":["' + (J $f) + '"]}')
  Check $c[1] ($r.code -eq 400 -and (ErrorCode $r) -eq 'post_process') "got $($r.code) $($r.body)"
}

# A modal dialog
$r = Call POST debug/dialog '{"seconds":12}'
Start-Sleep 3
$r = Call POST slice '{"plate":0}'
Check 'POST while a dialog is open -> 409 modal' ($r.code -eq 409 -and (ErrorCode $r) -eq 'modal') "got $($r.code) $($r.body)"
$r = Call GET status
Check 'status busy is modal while the dialog is open' ((Field $r 'busy') -eq 'modal') $r.body
Start-Sleep 12

"PASS $($script:pass) FAIL $($script:fail)"
exit ([int]($script:fail -ne 0))
