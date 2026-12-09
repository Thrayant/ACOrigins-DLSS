$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$repo = Split-Path -Parent (Split-Path -Parent $here)
$out  = Join-Path $repo 'bin\pq-linear-test'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$vcvars = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
$inc = "/I`"$repo\src`""
$cmd = "call `"$vcvars`" >nul 2>nul && cl /nologo /O2 /EHsc /MD /std:c++17 /W3 /utf-8 $inc `"$here\pq_linear_test.cpp`" /Fe`"$out\pq_linear_test.exe`" /Fo`"$out\\`" /link d3d11.lib"
cmd /c $cmd
exit $LASTEXITCODE
