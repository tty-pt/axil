# Installs axil as a user logon task or Windows service
param(
    [string]$Prefix = "$HOME\.local",
    [switch]$AsService
)

$AxilBin = Join-Path $Prefix "bin\axil.exe"
if (-not (Test-Path $AxilBin)) {
    $AxilBin = (Get-Command axil.exe -ErrorAction SilentlyContinue)?.Source
}

if ($AsService) {
    Write-Host "Registering axil Windows Service..."
    New-Service -Name "axil" -BinaryPathName "`"$AxilBin`" -d -p 8080" -DisplayName "Axil HTTP Server Daemon" -StartupType Automatic
    Start-Service -Name "axil"
} else {
    Write-Host "Registering axil Scheduled Task at logon..."
    $XmlTemplate = Get-Content (Join-Path $PSScriptRoot "axil.xml") -Raw
    $XmlContent = $XmlTemplate.Replace("@PREFIX@", $Prefix)
    $XmlPath = [System.IO.Path]::GetTempFileName() + ".xml"
    [System.IO.File]::WriteAllText($XmlPath, $XmlContent)
    schtasks.exe /Create /TN "Axil\axil" /XML $XmlPath /F
    Remove-Item $XmlPath
    schtasks.exe /Run /TN "Axil\axil"
}
Write-Host "axil service registered successfully."
