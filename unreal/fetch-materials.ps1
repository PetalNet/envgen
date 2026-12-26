<#
.SYNOPSIS
Downloads the scanned ground materials and rocks named in materials.json, once, and checks every file against its hash.

.EXAMPLE
./fetch-materials.ps1 -Directory C:\envgen\materials

Files already present with the right hash are not downloaded again. A file with the wrong hash is an error and is kept
for inspection under a .bad suffix.
#>
param(
	[Parameter(Mandatory)] [string] $Directory
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$materials = Get-Content (Join-Path $here 'materials.json') -Raw | ConvertFrom-Json
New-Item -ItemType Directory -Force $Directory | Out-Null
$script:downloaded = 0
function Get-Checked($path, $source) {
	if ((Test-Path $path) -and ((Get-FileHash $path -Algorithm MD5).Hash -eq $source.md5)) { return }
	Invoke-WebRequest -Uri $source.url -OutFile $path -UseBasicParsing
	$script:downloaded += (Get-Item $path).Length
	if ((Get-FileHash $path -Algorithm MD5).Hash -ne $source.md5) {
		Move-Item $path "$path.bad" -Force
		throw "$($source.url) does not match its recorded hash"
	}
}
foreach ($class in $materials.classes.PSObject.Properties) {
	foreach ($map in $class.Value.maps.PSObject.Properties) {
		Get-Checked (Join-Path $Directory "$($class.Name)_$($map.Name).jpg") $map.Value
	}
}
foreach ($rock in $materials.rocks.PSObject.Properties) {
	New-Item -ItemType Directory -Force (Join-Path $Directory 'rocks') | Out-Null
	foreach ($file in $rock.Value.files.PSObject.Properties) {
		Get-Checked (Join-Path $Directory "rocks/$($rock.Name)_$($file.Name)") $file.Value
	}
}
Copy-Item (Join-Path $here 'materials.json') (Join-Path $Directory 'materials.json') -Force
"downloaded $([math]::Round($downloaded / 1MB, 2)) MB into $Directory"
