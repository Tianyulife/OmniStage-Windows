param([string]$Version='1.1.0')
$ErrorActionPreference='Stop'
$taskRoot=Split-Path (Split-Path $PSScriptRoot)
Set-Location -LiteralPath $taskRoot
if($Version -ne '1.1.0'){throw 'Update release notes, filenames and version bindings before packaging another version'}
if(git status --porcelain){throw 'Commit source changes before generating release provenance'}
$commit=(git rev-parse HEAD).Trim()
$source=Join-Path $taskRoot 'dist/ost/Gum-Optimized'
$output=Join-Path $taskRoot "dist/releases/v$Version"
$stage=Join-Path $taskRoot ('build/release/'+[guid]::NewGuid().ToString('N'))
$runtime=Join-Path $stage 'runtime'
$relink=Join-Path $stage 'relink'
foreach($folder in @($output,$runtime,$relink)){New-Item -ItemType Directory -Force $folder | Out-Null}
$required=@('OST-Gum.exe','OST-GumSource.exe','OST-Capture.dll')
$hashes=[ordered]@{}
foreach($name in $required){
    $path=Join-Path $source $name
    if(!(Test-Path -LiteralPath $path)){throw "Missing binary $name"}
    $hashes[$name]=(Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    Copy-Item -LiteralPath $path -Destination $runtime
}
if(!([IO.File]::ReadAllText((Join-Path $taskRoot 'build/native/gum_hash.hpp')).Contains($hashes['OST-Capture.dll']))){throw 'DLL build binding mismatch'}
if(!([IO.File]::ReadAllText((Join-Path $taskRoot 'build/native/gum_source_hash.hpp')).Contains($hashes['OST-GumSource.exe']))){throw 'Controller build binding mismatch'}
$binding=[IO.File]::ReadAllText((Join-Path $taskRoot 'build/native/gum_targets.hpp'))
$engine=[regex]::Match($binding,'expectedImage\[\]="([a-f0-9]{64})"').Groups[1].Value
if($engine -ne '8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc'){throw 'Release notes bind audioeng 10.0.26100.10248; refuse a different image'}
$info=[ordered]@{version=$Version;source_commit=$commit;source_url="https://github.com/Tianyulife/OmniStage-Windows/tree/v$Version";architecture='windows-x86_64';frida='17.31.0';capture_abi=2;audioeng_version='10.0.26100.10248';audioeng_sha256=$engine;sha256=$hashes}
$info | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $output 'BUILD-INFO.json') -Encoding utf8NoBOM
Copy-Item -LiteralPath (Join-Path $output 'BUILD-INFO.json') -Destination $runtime
Copy-Item -LiteralPath (Join-Path $taskRoot 'docs/使用说明.md') -Destination (Join-Path $output 'USAGE.zh-CN.md')
Copy-Item -LiteralPath (Join-Path $output 'USAGE.zh-CN.md') -Destination (Join-Path $runtime '使用说明.md')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'PERFORMANCE.md') -Destination $runtime
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'THIRD-PARTY.md') -Destination $runtime
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'licenses') -Destination $runtime -Recurse
Copy-Item -LiteralPath (Join-Path $taskRoot "docs/releases/v$Version.md") -Destination (Join-Path $output 'RELEASE-NOTES.md')
New-Item -ItemType Directory -Force (Join-Path $relink 'objects'),(Join-Path $relink 'frida/core'),(Join-Path $relink 'frida/gum') | Out-Null
foreach($name in @('gum-agent.obj','gum-source.obj','gum-sender.obj','gum_targets.hpp','gum_hash.hpp','gum_source_hash.hpp')){
    Copy-Item -LiteralPath (Join-Path $taskRoot "build/native/$name") -Destination (Join-Path $relink 'objects')
}
foreach($name in @('core','gum')){
    foreach($extension in @('h','lib')){
        Copy-Item -LiteralPath (Join-Path $taskRoot ".deps/frida-native/$name/frida-$name.$extension") -Destination (Join-Path $relink "frida/$name")
    }
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'relink.cmd') -Destination $relink
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'THIRD-PARTY.md') -Destination $relink
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'licenses') -Destination $relink -Recurse
Copy-Item -LiteralPath (Join-Path $output 'BUILD-INFO.json') -Destination $relink
$sourceArchive=Join-Path $relink 'source.zip'
git archive --format=zip "--output=$sourceArchive" HEAD
if($LASTEXITCODE){throw 'Source archive failed'}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archives=@{'OmniStage-Gum-x64.zip'=$runtime;'OmniStage-Gum-Relink-x64.zip'=$relink}
foreach($name in $archives.Keys){
    $zip=Join-Path $output $name
    if(Test-Path -LiteralPath $zip){throw "Archive exists: $zip"}
    [IO.Compression.ZipFile]::CreateFromDirectory($archives[$name],$zip,[IO.Compression.CompressionLevel]::Optimal,$false)
}
$sums=foreach($name in @('OmniStage-Gum-x64.zip','OmniStage-Gum-Relink-x64.zip','USAGE.zh-CN.md','BUILD-INFO.json')){
    $hash=(Get-FileHash -LiteralPath (Join-Path $output $name) -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $name"
}
$sums | Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt') -Encoding utf8NoBOM
$test=Join-Path $stage 'verification'
[IO.Compression.ZipFile]::ExtractToDirectory((Join-Path $output 'OmniStage-Gum-x64.zip'),$test)
foreach($name in $required){
    if((Get-FileHash -LiteralPath (Join-Path $test $name) -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hashes[$name]){throw "Archive binary mismatch: $name"}
}
& (Join-Path $test 'OST-GumSource.exe') --preflight
if($LASTEXITCODE){throw 'Packaged preflight failed'}
Write-Output "Release v$Version source=$commit packaged and verified: $output"
