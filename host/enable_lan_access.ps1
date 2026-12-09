# Let phones / iPad / TV on your Wi-Fi reach Ballast running in the QNX VM (inside WSL2).
# Run in an ADMINISTRATOR PowerShell:   powershell -ExecutionPolicy Bypass -File host\enable_lan_access.ps1
# Undo with:                            powershell -ExecutionPolicy Bypass -File host\enable_lan_access.ps1 -Remove
param([switch]$Remove, [int]$Port = 8080)

$ruleName = "Ballast QNX demo (TCP $Port)"
# The laptop's Wi-Fi/Ethernet IPv4 address (first non-loopback, non-virtual adapter with a gateway)
$ip = (Get-NetIPConfiguration | Where-Object { $_.IPv4DefaultGateway -and $_.NetAdapter.Status -eq 'Up' } |
       Select-Object -First 1).IPv4Address.IPAddress

if ($Remove) {
    netsh interface portproxy delete v4tov4 listenaddress=$ip listenport=$Port | Out-Null
    Remove-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue
    Write-Host "Removed LAN access for port $Port."
    exit 0
}

if (-not $ip) { Write-Error "No active network adapter with a gateway found."; exit 1 }

# Windows forwards localhost:$Port into WSL2 already; relay the LAN address to it.
netsh interface portproxy add v4tov4 listenaddress=$ip listenport=$Port connectaddress=127.0.0.1 connectport=$Port | Out-Null
if (-not (Get-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Protocol TCP -LocalPort $Port `
        -Action Allow -Profile Private | Out-Null
}
Write-Host ""
Write-Host "Ballast is reachable on your network:"
Write-Host "  TV wall       http://${ip}:$Port/wall.html"
Write-Host "  iPad console  http://${ip}:$Port/console.html"
Write-Host "  Phone racks   http://${ip}:$Port/rack.html"
Write-Host "(Firewall rule applies to Private networks; set your Wi-Fi to Private if phones cannot connect.)"
