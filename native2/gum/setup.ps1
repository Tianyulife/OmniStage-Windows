$ErrorActionPreference='Stop'
$taskRoot=Split-Path (Split-Path $PSScriptRoot)
$destination=Join-Path $taskRoot '.deps/frida-native'
$packages=@{
    gum='eeefef1ceb9f10ec4036b086234de7a66746ca63be0b4c13b90809bb043a6e55'
    core='a787396e17a448185a520dc4ae8551aaf57d99f61e9dc3ec009af14b40f94a89'
}
foreach($name in @('gum','core')){
    $folder=Join-Path $destination $name
    New-Item -ItemType Directory -Force $folder | Out-Null
    $archive=Join-Path $destination "$name.exe"
    if(!(Test-Path -LiteralPath $archive)){
        Invoke-WebRequest "https://github.com/frida/frida/releases/download/17.31.0/frida-$name-devkit-17.31.0-windows-x86_64.exe" -OutFile $archive
    }
    if((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $packages[$name]){throw "Frida $name devkit SHA256 mismatch"}
    $process=Start-Process -FilePath $archive -ArgumentList '-y',('-o"'+$folder+'"') -WindowStyle Hidden -PassThru -Wait
    if($process.ExitCode){throw "Cannot extract Frida $name devkit"}
    Write-Output "Verified Frida 17.31.0 $name x64 devkit"
}
