$ErrorActionPreference = "Continue"
$ProgressPreference = "SilentlyContinue"

function Say($m) { Write-Host "### $m" }

$root = $PSScriptRoot
$outDir = Join-Path $root "out"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

Say "workspace = $root"

# ---------- 1. nuget.exe ----------
$nuget = Join-Path $root "nuget.exe"
if (-not (Test-Path $nuget)) {
    Say "downloading nuget.exe"
    try {
        Invoke-WebRequest -Uri "https://dist.nuget.org/win-x86-commandline/latest/nuget.exe" -OutFile $nuget -TimeoutSec 120
        Say "nuget.exe ok"
    } catch { Say "nuget download FAILED: $($_.Exception.Message)" }
}

# ---------- 2. WDK via NuGet ----------
$wdkDir = Join-Path $root "wdk"
New-Item -ItemType Directory -Force -Path $wdkDir | Out-Null
foreach ($pkg in @("Microsoft.Windows.WDK.x64", "Microsoft.Windows.WDK.ARM64")) {
    Say "installing $pkg"
    & $nuget install $pkg -Version 10.0.28000.3231 -OutputDirectory $wdkDir -NonInteractive -DirectDownload 2>&1 | Select-Object -Last 5
}

Say "---- wdk tree (depth 2) ----"
Get-ChildItem $wdkDir -Directory | ForEach-Object {
    Write-Host ("PKG: " + $_.Name)
    Get-ChildItem $_.FullName -Directory -ErrorAction SilentlyContinue | ForEach-Object { Write-Host ("   " + $_.Name) }
}

# ---------- 3. locate km headers / libs ----------
$ntddk = Get-ChildItem $wdkDir -Recurse -Filter "ntddk.h" -ErrorAction SilentlyContinue |
         Where-Object { $_.DirectoryName -like "*\km" } | Select-Object -First 1
if (-not $ntddk) {
    Say "ntddk.h NOT FOUND, dumping any km dirs:"
    Get-ChildItem $wdkDir -Recurse -Directory -Filter "km" -ErrorAction SilentlyContinue | Select-Object -First 10 -ExpandProperty FullName
    exit 1
}
$kmInc = $ntddk.DirectoryName
Say "km include = $kmInc"
$verDir = Split-Path $kmInc -Parent
Say "version dir = $verDir"
Get-ChildItem $verDir -Directory -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name | ForEach-Object { Write-Host ("   inc: " + $_) }

$ntos = Get-ChildItem $wdkDir -Recurse -Filter "ntoskrnl.lib" -ErrorAction SilentlyContinue |
        Where-Object { $_.DirectoryName -like "*\km\arm64" } | Select-Object -First 1
if (-not $ntos) {
    Say "arm64 ntoskrnl.lib NOT FOUND, dumping km lib dirs:"
    Get-ChildItem $wdkDir -Recurse -Directory -Filter "arm64" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -like "*\km\*" } | Select-Object -First 10 -ExpandProperty FullName
    Get-ChildItem $wdkDir -Recurse -Filter "ntoskrnl.lib" -ErrorAction SilentlyContinue | Select-Object -First 10 -ExpandProperty FullName
}
$kmLib = if ($ntos) { $ntos.DirectoryName } else { $null }
Say "km lib     = $kmLib"

# ---------- 4. MSVC arm64 tools ----------
$cl = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "cl.exe" -ErrorAction SilentlyContinue |
      Where-Object { $_.FullName -match "Hostx64\\arm64\\cl\.exe$" } | Select-Object -First 1
if (-not $cl) {
    Say "arm64 cl.exe NOT FOUND; dumping candidate hosts:"
    Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "cl.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 20 -ExpandProperty FullName
    exit 1
}
$clDir = $cl.DirectoryName
$link = Join-Path $clDir "link.exe"
Say "cl   = $($cl.FullName)"
Say "link = $link"
if (-not (Test-Path $link)) { Say "link.exe missing next to cl" ; exit 1 }

# ---------- 5. compile ----------
$objDir = Join-Path $root "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$incArgs = @("/I$kmInc")
foreach ($sub in @("shared", "ucrt", "crt")) {
    $p = Join-Path $verDir $sub
    if (Test-Path $p) { $incArgs += "/I$p" }
}
# 兜底：若 shared/ucrt 不在同层，递归找 excpt.h 所在目录
if (-not (Test-Path (Join-Path $verDir "ucrt"))) {
    $exc = Get-ChildItem $wdkDir -Recurse -Filter "excpt.h" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($exc) {
        Say "fallback excpt.h dir = $($exc.DirectoryName)"
        $incArgs += "/I$($exc.DirectoryName)"
        $sh = Get-ChildItem $wdkDir -Recurse -Filter "specstrings.h" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($sh) { $incArgs += "/I$($sh.DirectoryName)" }
    }
}
Say "include args: $($incArgs -join ' ')"

$src = Join-Path $root "src\lgv30dsi.c"
if (-not (Test-Path $src)) { $src = Join-Path $root "lgv30dsi.c" }
Say "source = $src"

$defs = @("/D_ARM64_", "/DARM64", "/D_WIN64", "/DNT", "/D_WDM", "/DPOOL_NX_OPTIN=1", "/D_UNICODE", "/DUNICODE")
$compile = @("/c", "/nologo", "/GS-", "/Zl", "/O2", "/W3", "/WX-") + $defs + $incArgs +
           @("/Fo:$objDir\", $src)
Say "cl $($compile -join ' ')"
& $cl.FullName @compile 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "COMPILE FAILED ($LASTEXITCODE)"; exit 1 }

# ---------- 6. link ----------
$sysPath = Join-Path $outDir "lgv30dsi.sys"
$libs = @()
foreach ($n in @("ntoskrnl.lib", "hal.lib", "BufferOverflowK.lib", "wdmsec.lib")) {
    if ($kmLib -and (Test-Path (Join-Path $kmLib $n))) { $libs += $n }
}
Say "libs = $($libs -join ', ')"

$linkArgs = @("/NOLOGO", "/DRIVER", "/SUBSYSTEM:NATIVE", "/MACHINE:ARM64", "/ENTRY:DriverEntry",
              "/NODEFAULTLIB", "/OPT:REF", "/OPT:ICF", "/INCREMENTAL:NO",
              "/OUT:$sysPath")
if ($kmLib) { $linkArgs += "/LIBPATH:$kmLib" }
$linkArgs += @("$objDir\lgv30dsi.obj")
$linkArgs += $libs
Say "link $($linkArgs -join ' ')"
& $link @linkArgs 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "LINK FAILED ($LASTEXITCODE)"; exit 1 }

Say "built: $sysPath ($((Get-Item $sysPath).Length) bytes)"

# ---------- 7. sign ----------
$signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\x64\\" } | Select-Object -First 1
if (-not $signtool) { $signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue | Select-Object -First 1 }
Say "signtool = $($signtool.FullName)"

$pfx = Join-Path $root "dsi.pfx"
$cer = Join-Path $root "dsi.cer"
$pwdPlain = "lgv30dsi"
$pwd = ConvertTo-SecureString -String $pwdPlain -Force -AsPlainText

$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=LGV30 DSI Helper" `
        -CertStoreLocation "Cert:\CurrentUser\My" -HashAlgorithm SHA256 `
        -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(5)
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pwd | Out-Null
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Say "cert thumbprint = $($cert.Thumbprint)"

if ($signtool) {
    & $signtool.FullName sign /fd SHA256 /f $pfx /p $pwdPlain /v $sysPath 2>&1 | ForEach-Object { Write-Host $_ }
} else {
    Say "signtool missing, sys is unsigned"
}

Copy-Item $cer (Join-Path $outDir "lgv30dsi.cer") -Force
Get-ChildItem $outDir | ForEach-Object { Say ("artifact: " + $_.Name + "  " + $_.Length + " bytes") }
