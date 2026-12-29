$ErrorActionPreference='Stop'
$taskRoot=Split-Path (Split-Path $PSScriptRoot)
$imagePath=Join-Path $env:WINDIR 'System32/audioeng.dll'
$digest=(Get-FileHash -LiteralPath $imagePath -Algorithm SHA256).Hash.ToLowerInvariant()
$supported=@('0d0d3f8a235f777cc8c4cd544c03db9cbeb3086ea93b6874971275f511597500','8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc')
if($digest -notin $supported){throw "Unsupported audioeng.dll: $digest"}
$image=[IO.File]::ReadAllBytes($imagePath)
$pe=[BitConverter]::ToInt32($image,0x3c)
$count=[BitConverter]::ToUInt16($image,$pe+6)
$table=$pe+24+[BitConverter]::ToUInt16($image,$pe+20)
$symbols=Get-Content -LiteralPath (Join-Path $taskRoot 'audioeng_symbols.json') -Raw | ConvertFrom-Json
$rows=[Collections.Generic.List[string]]::new()
$seen=[Collections.Generic.HashSet[uint32]]::new()
foreach($symbol in $symbols){
    $name=$symbol.name
    $kind=if($name.StartsWith('?APOProcess@CAudioLimiter@@')){6}
    elseif($name.StartsWith('?Process@MainPluginRenderer@')){1}
    elseif($name.Contains('AsarEncoderWrapper@')){
        if($name.StartsWith('?SetAudioObject@')){2}
        elseif($name.StartsWith('?SetAudioObjectWithMetadataReader@')){3}
        elseif($name.StartsWith('?Process@')){4}
        elseif($name.StartsWith('?Reset@') -or $name.StartsWith('??_G')){5}
        else{0}
    }else{0}
    if(!$kind){continue}
    $rva=[Convert]::ToUInt32($symbol.rva.Substring(2),16)
    if(!$seen.Add($rva)){continue}
    $offset=-1
    for($i=0;$i -lt $count;$i++){
        $section=$table+40*$i
        $start=[BitConverter]::ToUInt32($image,$section+12)
        $size=[Math]::Min([BitConverter]::ToUInt32($image,$section+8),[BitConverter]::ToUInt32($image,$section+16))
        if($rva -ge $start -and $rva+16 -le $start+$size){$offset=[BitConverter]::ToUInt32($image,$section+20)+$rva-$start;break}
    }
    if($offset -lt 0){throw "Invalid symbol $name"}
    $bytes=($image[$offset..($offset+15)] | ForEach-Object { '0x{0:x2}' -f $_ }) -join ','
    $rows.Add("    {0x$($rva.ToString('x')), $kind, {$bytes}},")
}
if($rows.Count -lt 5){throw 'Missing hook symbols'}
$output=Join-Path $taskRoot 'build/native/gum_targets.hpp'
New-Item -ItemType Directory -Force (Split-Path $output) | Out-Null
$header="#pragma once`nstruct Target { uint32_t rva,kind; unsigned char bytes[16]; };`ninline constexpr char expectedImage[]=`"$digest`";`ninline constexpr Target targets[]={`n$($rows -join "`n")`n};`n"
[IO.File]::WriteAllText($output,$header,[Text.UTF8Encoding]::new($false))
Write-Output "Verified audioeng $digest, $($rows.Count) native hook targets"
