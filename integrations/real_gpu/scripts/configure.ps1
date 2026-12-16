param([Parameter(Mandatory)][string]$Destination,[Parameter(Mandatory)][string]$CudaRoot,
      [string]$Ptx,[string]$PtxDetail,[string]$Matrix,[string]$Publish,[string]$PtxNative,[string]$ScopedNative,[string]$ScopedTarget,[string]$HostCli)
$ErrorActionPreference='Stop'
$cuda=(Resolve-Path -LiteralPath $CudaRoot).Path
$runtime=@('bin','bin/x64','lib','lib64','lib/x64','targets/x86_64-linux/lib','extras/CUPTI/lib64','extras/CUPTI/lib/x64' | ForEach-Object { Join-Path $cuda $_ } | Where-Object {Test-Path -LiteralPath $_})
$env:PATH=(@($runtime)+$env:PATH) -join [IO.Path]::PathSeparator
$libraryFilter=if($IsWindows){'*.dll'}else{'lib*.so*'}
$entries=[ordered]@{}
foreach($pair in @(@('ptx',$Ptx),@('ptx-access',$PtxDetail),@('matrix',$Matrix),@('publish',$Publish),@('ptx-native',$PtxNative),@('scoped-native',$ScopedNative),@('scoped-target',$ScopedTarget),@('host',$HostCli))){
 $slot,$file=$pair
 if(!$file){continue}
 $binary=(Resolve-Path -LiteralPath $file).Path
 $bin=Split-Path $binary
 $env:GGML_BACKEND_PATH=$bin
 $raw=& $binary capabilities
 if($LASTEXITCODE){throw "Cannot query $binary"}
 $cap=($raw -join [Environment]::NewLine) | ConvertFrom-Json -AsHashtable
 $expected=if($slot -in @('ptx-access','ptx-native')){'ptx'}elseif($slot -in @('scoped-native','scoped-target')){'scoped-model'}else{$slot}
 if($cap.method -ne $expected){throw "Wrong adapter for $slot"}
 if($slot -eq 'ptx' -and $cap.variant -ne 'result'){throw 'PTX default requires the result device variant'}
 if($slot -eq 'ptx-access' -and $cap.variant -ne 'detail'){throw 'PTX access requires a detailed device variant'}
 if($slot -eq 'ptx-native' -and $cap.variant -ne 'ptx-native'){throw 'PTX native reference requires the uninstrumented build'}
 $products=foreach($product in @((Get-Item -LiteralPath $binary)) + @(Get-ChildItem -File -LiteralPath $bin -Filter $libraryFilter)){
    [ordered]@{path=$product.FullName;sha256=(Get-FileHash -Algorithm SHA256 -LiteralPath $product.FullName).Hash.ToLowerInvariant()}
 }
 $cap['adapter_sha256']=$products[0].sha256
 $entries[$slot]=[ordered]@{binary=$binary;capabilities=$cap;products=@($products)}
}
if($entries.Count -eq 0){throw 'Supply at least one built adapter'}
if($IsWindows -and $ScopedNative -and $ScopedTarget){
 $collectors=@(@($ScopedNative,$ScopedTarget) | ForEach-Object {
     $dll=Join-Path (Split-Path -Parent $_) 'gpu-ra-activity.dll'
     (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash
 })
 if($collectors[0] -cne $collectors[1]){throw 'Scoped native and controlled probes require byte-identical CUPTI collectors'}
}
$target=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
[void][IO.Directory]::CreateDirectory($target)
$path=Join-Path $target 'adapters.local.json'
$manifest=[ordered]@{schema=1;runtime_path=$runtime;adapters=$entries}
$temp=Join-Path $target ("adapters."+[guid]::NewGuid().ToString('N')+'.tmp')
$manifest | ConvertTo-Json -Depth 12 | Set-Content -Encoding utf8NoBOM -LiteralPath $temp
[IO.File]::Move($temp,$path,$true)
if([IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'gpu-ra.ps1')) -ne (Join-Path $target 'gpu-ra.ps1')){
 Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'gpu-ra.ps1') -Destination (Join-Path $target 'gpu-ra.ps1')
}
Write-Output (Join-Path $target 'gpu-ra.ps1')
if ($IsLinux) {
 $launcher=Join-Path $target 'gpu-ra'
 $shell=(Get-Process -Id $PID).Path
 # A project-local PowerShell works even when pwsh is absent from the user's PATH.
 $quotedShell="'"+$shell.Replace("'","'\''")+"'"
 $shim="#!/bin/sh`nexec $quotedShell -NoProfile -File "+'"$(dirname -- "$0")/gpu-ra.ps1" "$@"'+"`n"
 [IO.File]::WriteAllText($launcher,$shim)
 & chmod +x -- $launcher
 if($LASTEXITCODE){throw 'Could not make the Linux entry point executable'}
}
