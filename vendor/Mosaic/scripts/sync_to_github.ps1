# Mirror the standalone working copy into the GitHub clone (publish step),
# excluding .git and build artifacts. Review the clone's git status after
# running, then commit + push from there.
$ErrorActionPreference = "Stop"
$src = Split-Path -Parent $PSScriptRoot
$dst = if ($env:MOSAIC_PUBLISH_DIR) { $env:MOSAIC_PUBLISH_DIR } else { throw "MOSAIC_PUBLISH_DIR is not set, so there is no GitHub clone to mirror into. Set it to the clone's folder and run again." }

robocopy $src $dst /MIR /NFL /NDL /NJH `
    /XD .git bin bin-int ide ide-md .vs `
    /XF *.user *.slnx *.sln

# robocopy exit codes < 8 are success (0 = no change, 1 = files copied, etc.).
if ($LASTEXITCODE -ge 8) { Write-Error "robocopy failed ($LASTEXITCODE)"; exit 1 }
Write-Host "Synced $src -> $dst. Review with: git -C `"$dst`" status"
exit 0
