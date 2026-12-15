# Instala o Saimo TV Downloader mais recente a partir dos releases do GitHub.
$ErrorActionPreference = 'Stop'
$repo = 'raillen/movie-downloader'
$url = "https://github.com/$repo/releases/latest/download/saimotv-downloader-windows-x86_64.zip"
$dest = Join-Path $env:LOCALAPPDATA 'Programs\SaimoTVDownloader'
$tmp = Join-Path $env:TEMP 'saimotv-install'

Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Path $tmp -Force | Out-Null
Write-Host "Baixando $url..."
Invoke-WebRequest -Uri $url -OutFile (Join-Path $tmp 'app.zip')
Expand-Archive -Path (Join-Path $tmp 'app.zip') -DestinationPath $tmp -Force
New-Item -ItemType Directory -Path $dest -Force | Out-Null
Copy-Item (Join-Path $tmp 'dist\*') $dest -Recurse -Force
Remove-Item $tmp -Recurse -Force

$ws = New-Object -ComObject WScript.Shell
foreach ($dir in @([Environment]::GetFolderPath('Desktop'), [Environment]::GetFolderPath('Programs'))) {
    $lnk = $ws.CreateShortcut((Join-Path $dir 'Saimo TV Downloader.lnk'))
    $lnk.TargetPath = Join-Path $dest 'run-saimotv-downloader.bat'
    $lnk.WorkingDirectory = $dest
    $lnk.Save()
}
Write-Host "Instalado em $dest"
