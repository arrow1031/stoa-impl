$ver = $PSVersionTable.PSVersion.ToString()
$files = @('F:\Workspace\_t1tmp\loads\read1m.ps1','F:\Workspace\_t1tmp\loads\loadlib.ps1','F:\Workspace\_t1tmp\loads\selftest.ps1','F:\Workspace\_t1tmp\loads\install_load.ps1','F:\Workspace\_t1tmp\round_once.ps1')
foreach ($f in $files) {
  $tok = $null; $err = $null
  [System.Management.Automation.Language.Parser]::ParseFile($f, [ref]$tok, [ref]$err) | Out-Null
  'PS ' + $ver + '  ' + $f + '  errors=' + $err.Count
  $i = 0
  foreach ($e in $err) { $i++; '   E' + $i + ' line=' + $e.Extent.StartLineNumber + ' id=' + $e.ErrorId + ' msg=' + $e.Message }
}
