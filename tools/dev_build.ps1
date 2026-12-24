param(
  [string]$BuildDir = "D:\jcc\build",
  [string]$Targets = "",
  [switch]$NoSdk,
  [string]$BuildType = "RelWithDebInfo",
  [switch]$Test,
  [string]$CtestExtra = ""
)

$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { Write-Error "vcvars64.bat not found: $vcvars"; exit 1 }

$sdkFlag = if ($NoSdk) { "-DJCC_WITH_SDK=OFF" } else { "-DJCC_WITH_SDK=ON" }
$cfg = "cmake -S D:\jcc -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=$BuildType $sdkFlag"
$bld = "cmake --build $BuildDir"
$tlist = @($Targets -split ',' | Where-Object { $_.Trim() -ne "" })
if ($tlist.Count -gt 0) { $bld += " --target " + ($tlist -join " ") }

$cmdLine = "`"$vcvars`" >nul && cd /d D:\jcc && $cfg && $bld"
if ($Test) {
  $cmdLine += " && ctest --test-dir $BuildDir --output-on-failure"
  if ($CtestExtra -ne "") { $cmdLine += " $CtestExtra" }
}

& cmd.exe /d /c $cmdLine
exit $LASTEXITCODE
