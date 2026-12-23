# Downloads the files the build needs that aren't in this repository, from their official sources, and checks them:
#   NVIDIA DLSS SDK 310.9.16 (headers and library)  -> third_party\ngx             NVIDIA RTX SDKs License
#   NVIDIA Streamline SDK 2.14.16 (DLLs)            -> third_party\streamline\bin  MIT
#   NVIDIA nvngx_dlssg.dll (from the Streamline SDK)-> third_party\streamline\bin  NVIDIA RTX SDKs License
#   AMD FSR SDK 2.4.0 (signed DLLs)                 -> third_party\ffx\bin         AMD licence, binary form only
# By running it you accept those licences. Don't commit or re-upload NVIDIA's DLSS files.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Windows PowerShell downloads very slowly with the progress bar on
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$tp = Join-Path $PSScriptRoot 'third_party'
$dl = Join-Path $PSScriptRoot 'downloads'

function Test-Hash($path, $sha256) {
    (Test-Path $path) -and ((Get-FileHash $path -Algorithm SHA256).Hash -eq $sha256)
}

function Get-Checked($url, $path, $sha256) {
    if (Test-Hash $path $sha256) { return }
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    Write-Host "Downloading $(Split-Path $path -Leaf)"
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $path
    if (-not (Test-Hash $path $sha256)) { Remove-Item $path; throw "$url doesn't have the expected SHA-256" }
}

$dlss = 'https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16'
Get-Checked "$dlss/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib" (Join-Path $tp 'ngx/lib/nvsdk_ngx_s.lib') '7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765'
Get-Checked "$dlss/LICENSE.txt" (Join-Path $tp 'ngx/LICENSE.txt') 'd4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0'
$headers = [ordered]@{
    'nvsdk_ngx.h' = 'dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848'
    'nvsdk_ngx_defs.h' = 'ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e'
    'nvsdk_ngx_helpers.h' = '5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471'
    'nvsdk_ngx_helpers_cuda.h' = 'f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042'
    'nvsdk_ngx_helpers_d3d.h' = 'ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba'
    'nvsdk_ngx_loader.h' = 'abdf5f66a692620538357d29fdf78e3e2a677ee8140b7a638962ecb766585e75'
    'nvsdk_ngx_params.h' = '943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc'
}
foreach ($name in $headers.Keys) { Get-Checked "$dlss/include/$name" (Join-Path $tp "ngx/include/$name") $headers[$name] }

$sl = [ordered]@{
    'nvngx_dlssg.dll' = '8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7'
    'sl.common.dll' = '38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75'
    'sl.dlss_g.dll' = '3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f'
    'sl.interposer.dll' = 'b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf'
    'sl.pcl.dll' = '5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770'
    'sl.reflex.dll' = '443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122'
}
$bin = Join-Path $tp 'streamline/bin'
if ($sl.Keys | Where-Object { -not (Test-Hash (Join-Path $bin $_) $sl[$_]) }) {
    $zip = Join-Path $dl 'streamline-sdk-v2.14.16.zip'
    Write-Host 'Streamline SDK: about 276 MB'
    Get-Checked 'https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip' $zip '32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b'
    New-Item -ItemType Directory -Force $bin | Out-Null
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($name in $sl.Keys) {
            $entry = $archive.Entries | Where-Object { $_.FullName.Replace('\', '/') -eq "bin/x64/$name" }
            $target = Join-Path $bin $name
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $true)
            if (-not (Test-Hash $target $sl[$name])) { throw "$name doesn't have the expected SHA-256" }
        }
    }
    finally { $archive.Dispose() }
}

$fsr = 'https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin'
Get-Checked "$fsr/amd_fidelityfx_framegeneration_dx12.dll" (Join-Path $tp 'ffx/bin/amd_fidelityfx_framegeneration_dx12.dll') 'e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6'
Get-Checked "$fsr/amd_fidelityfx_loader_dx12.dll" (Join-Path $tp 'ffx/bin/amd_fidelityfx_loader_dx12.dll') 'e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb'
Get-Checked "$fsr/amd_fidelityfx_upscaler_dx12.dll" (Join-Path $tp 'ffx/bin/amd_fidelityfx_upscaler_dx12.dll') 'aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace'

Write-Host 'All dependencies are in third_party. Next: build.bat'
