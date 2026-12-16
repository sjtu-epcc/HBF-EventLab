# PowerShell 7. Use the native exit code and preserve each model argument.
$ErrorActionPreference='Stop'
$entryWatch=[Diagnostics.Stopwatch]::StartNew()
$callerPath=$env:PATH
$callerBackend=[Environment]::GetEnvironmentVariable('GGML_BACKEND_PATH')
$callerLibraries=[Environment]::GetEnvironmentVariable('LD_LIBRARY_PATH')
try {
 $values=@($args)
 function Option([string]$Name,[string]$Default){
    for($i=1;$i -lt $values.Count;$i++){
        $key=$values[$i]
        if($key -eq '--native-reference'){continue}
        if($i+1 -ge $values.Count){throw "Missing value for $key"}
        $i++
        if($key -eq $Name){return $values[$i]}
    }
    return $Default
 }
 $bridge=$false
 if($values.Count -gt 0 -and $values[0] -ceq 'replay'){
    $path=Option '--trace' ''
    if(!$path){throw 'Replay requires --trace FILE or DIRECTORY'}
    $action=Option '--action' 'verify'
    if($action -cnotin @('verify','simulate')){throw 'Unsupported replay action'}
    if(Test-Path -LiteralPath $path -PathType Leaf){
       $record=Get-Content -Raw -Encoding utf8 -LiteralPath $path | ConvertFrom-Json -AsHashtable -Depth 100
       if($record.header.format -cin @('model_selected_logical_v1','model_selected_logical_v2')){
          $python=if($IsWindows){'python'}else{'python3'}
          $arguments=@($action)
          for($i=1;$i -lt $values.Count;$i+=2){
             $key=$values[$i]
             if($i+1 -ge $values.Count){throw "Missing value for $key"}
             if($key -ceq '--action'){continue}
             if($key -ceq '--trace'){$key='--record'}
             $arguments+=@($key,$values[$i+1])
          }
          & $python -B (Join-Path $PSScriptRoot '../src/runtime/source_replay.py') @arguments
          exit $LASTEXITCODE
       }
       if($record.schema -cne 'gpu_ra_configured_reads_v1'){throw 'Unsupported record file'}
       $bridge=$true
       $override=Option '--override' ''
       if(($action -ceq 'simulate') -ne [bool]$override){throw 'Configured simulation requires an override; verify uses the recorded configuration'}
       $values=@('bridge-replay',$path)
       if($override){$values+=$override}
    }else{
       if($action -cne 'verify' -or (Option '--override' '')){throw 'Captured adapter traces support verify with original arrivals'}
       if('--action' -cin $values){$values=@('replay','--trace',$path)}
    }
 }
 $manifest=if($env:GPU_RA_ADAPTERS){$env:GPU_RA_ADAPTERS}else{Join-Path $PSScriptRoot 'adapters.local.json'}
 $registry=Get-Content -Raw -Encoding utf8 -LiteralPath $manifest | ConvertFrom-Json -AsHashtable
 if($registry.schema -ne 1){throw 'Unsupported adapter manifest'}
 if($values.Count -eq 1 -and $values[0] -eq 'capabilities'){
    $caps=foreach($key in $registry.adapters.Keys){$registry.adapters[$key].capabilities}
    $platform=if($IsLinux){'Linux x86_64'}else{'Windows x64'}
    [ordered]@{platform=$platform;default_method='ptx';default_mode='result';adapters=@($caps)} | ConvertTo-Json -Depth 10
    exit 0
 }
 if($values.Count -eq 0){throw 'Use gpu-ra capabilities, check-protocol, run or replay'}
 $scopedPlan=$null
 $scopedCase=$null
 if($values[0] -in @('inventory','native-audit','plan','calibrate','run-plan')) {
    $caseFile=Option '--case' ''
    $planFile=Option '--plan' ''
    if($caseFile){$scopedCase=Get-Content -Raw -Encoding utf8 -LiteralPath $caseFile|ConvertFrom-Json -AsHashtable}
    if($planFile){
        $scopedPlan=Get-Content -Raw -Encoding utf8 -LiteralPath $planFile|ConvertFrom-Json -AsHashtable -Depth 100
        if($scopedPlan.schema -in @('gpu_ra.target_model_plan.v1','gpu_ra.vllm_target_plan.v1')){$scopedCase=$scopedPlan.case}
    }
 }
 $commandFramework=if('--framework' -cin $values){Option '--framework' ''}else{''}
 $frameworks=@($scopedCase.framework,$scopedPlan.framework,$commandFramework) | Where-Object { $_ } | Sort-Object -Unique -CaseSensitive
 if(@($frameworks).Count -gt 1){throw 'Framework disagrees with case or plan'}
 $framework=if($frameworks){@($frameworks)[0]}else{'llama'}
 if($framework -cnotin @('llama','vllm')){throw "Unsupported framework '$framework'"}
 if($framework -ceq 'vllm' -and $values[0] -ne 'replay'){
    $adapterKey='vllm'
    if('vllm.olmoe_w2_f16_rowblock_serial.v1' -cin @($scopedCase.capability,$scopedPlan.capability)){$adapterKey='vllm-moe'}
    if(!$registry.adapters.ContainsKey($adapterKey)){throw "vLLM adapter is not installed for $adapterKey"}
    $adapter=$registry.adapters[$adapterKey]
    if($adapter.framework -cne 'vllm' -or $values[0] -cnotin $adapter.commands){throw 'Unsupported vLLM command'}
    $launcher=$adapter.launcher
    $products=@($adapter.products)
    if(!$launcher.executable -or !$launcher.argv_prefix -or
       $launcher.executable -cnotin $products.path -or $launcher.argv_prefix[-1] -cnotin $products.path){throw 'Incomplete vLLM launcher identity'}
    foreach($item in $products){
       if((Get-FileHash -Algorithm SHA256 -LiteralPath $item.path).Hash -ine $item.sha256){throw "Installed product changed: $($item.path)"}
    }
    $prefix=@($launcher.argv_prefix)
    & $launcher.executable @prefix @values
    exit $LASTEXITCODE
 }
 if($commandFramework){
    $filtered=for($i=0;$i -lt $values.Count;$i++){
       if($values[$i] -ceq '--framework'){$i++;continue}
       $values[$i]
    }
    $values=@($filtered)
 }
 if($bridge){$slot='host'}
 elseif($null -ne $scopedCase -and $scopedCase.clock_mode -in @('serialized_target_v1','ptx_serial_tile_target_v1')) {
    $slot=if($values[0] -ceq 'run-plan' -and $scopedCase.adapter -ceq 'ptx'){'scoped-target'}else{'scoped-native'}
 }elseif($values[0] -in @('inventory','native-audit') -or ($values[0] -eq 'contract-test' -and $values[1] -in @('collector','tile-calibrate'))){
    $slot='ptx-native'
 }elseif($values[0] -in @('check-protocol','contract-test','plan','run-plan')){
    $slot='ptx'
 }elseif($values[0] -eq 'calibrate' -and (Option '--method' '') -eq 'matrix'){
    $slot='matrix'
 }elseif($values[0] -eq 'run'){
    $method=Option '--method' 'ptx'
    $slot=if($method -eq 'ptx' -and (Option '--trace-scope' '') -eq 'access'){'ptx-access'}else{$method}
 }elseif($values[0] -eq 'replay'){
    $path=Option '--trace' ''
    if(!$path){throw 'Replay requires --trace DIR'}
    $header=Get-Content -Raw -Encoding utf8 -LiteralPath (Join-Path $path 'header.json') | ConvertFrom-Json -AsHashtable
    if($header.schema -ceq 'gpu_ra.trace.v1') {$slot='host'}
    elseif($header.schema -ceq 'gpu-ra.media.v1' -and $header.method -ceq 'ptx') {$slot='ptx'}
    elseif($header.format -ceq 'gpu-ra.adapter-media.v1' -and $header.method -cin @('matrix','publish')) {$slot=$header.method}
    else {[Console]::Error.WriteLine('{"status":"failed","error_code":"UNKNOWN_SCHEMA","error_category":"INVALID_CONFIGURATION","exit_code":"2"}');exit 2}
 }else{throw "Unknown command $($values[0])"}
 if(!$registry.adapters.ContainsKey($slot)){throw "Adapter '$slot' is unavailable in this installation"}
 $adapter=$registry.adapters[$slot]
 foreach($item in $adapter.products){
    if((Get-FileHash -Algorithm SHA256 -LiteralPath $item.path).Hash -ne $item.sha256){throw "Installed product changed: $($item.path)"}
 }
 $env:GGML_BACKEND_PATH=Split-Path $adapter.binary
 $env:PATH=(@($registry.runtime_path)+$env:GGML_BACKEND_PATH+$env:PATH) -join [IO.Path]::PathSeparator
 if($IsLinux){
    $libs=@($env:GGML_BACKEND_PATH)+@($registry.runtime_path)
    if($callerLibraries){$libs+=$callerLibraries}
    $env:LD_LIBRARY_PATH=$libs -join [IO.Path]::PathSeparator
 }
 if($values[0] -ne 'run'){
    & $adapter.binary @values
    exit $LASTEXITCODE
 }
 $raw=& $adapter.binary @values
 $nativeCode=$LASTEXITCODE
 if($nativeCode){exit $nativeCode}
 $result=($raw -join [Environment]::NewLine) | ConvertFrom-Json -AsHashtable -Depth 32
 $result['entry_wall_ms']=$entryWatch.Elapsed.TotalMilliseconds
 $summary=$result | ConvertTo-Json -Depth 32 -Compress
 $out=Option '--output' ''
 if($out){
    $resultFile=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath((Join-Path $out 'result.json'))
    [IO.File]::WriteAllText($resultFile,$summary+[Environment]::NewLine)
 }
 Write-Output $summary
 exit 0
}catch{
 [Console]::Error.WriteLine(([ordered]@{status='failed';error=$_.Exception.Message} | ConvertTo-Json -Compress))
 exit 1
}finally{
 $env:PATH=$callerPath
 [Environment]::SetEnvironmentVariable('GGML_BACKEND_PATH',$callerBackend)
 if($IsLinux){[Environment]::SetEnvironmentVariable('LD_LIBRARY_PATH',$callerLibraries)}
}
