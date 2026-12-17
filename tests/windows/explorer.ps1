# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later

# Automate the views of actual explorer.exe windows. No global keystrokes,
# clipboard, fallback to filesystem cmdlets, or closing pre-existing windows.
$ErrorActionPreference = 'Stop'
if (-not [Environment]::UserInteractive -or (Split-Path $PWD -Leaf) -notmatch '^state-[a-zA-Z0-9]{6}$' `
    -or !(Test-Path -LiteralPath '.\ready')) {
    throw 'Expected the interactive KIODrive E2E sandbox'
}
$shell = New-Object -ComObject Shell.Application
$existing = @($shell.Windows() | ForEach-Object { $_.HWND })
$owned = @()

function Open-View([string] $directory) {
    $allowed = @("$PWD\sync\Fixture", "$PWD\outside") | Where-Object {
        $directory -eq $_ -or $directory.StartsWith("$_\", [StringComparison]::OrdinalIgnoreCase)
    }
    if (!$allowed) { throw "Not a fixture: $directory" }
    $shell.Explore($directory)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.Elapsed.TotalSeconds -lt 12) {
        foreach ($window in $shell.Windows()) {
            if ($existing -contains $window.HWND) { continue }
            if ($window.FullName -ine "$env:SystemRoot\explorer.exe") { continue }
            if ($window.Document.Folder.Self.Path -ieq $directory) {
                $script:owned += $window
                Write-Host "explorer.exe HWND=$($window.HWND) $directory"
                return $window.Document
            }
        }
        Start-Sleep -Milliseconds 150
    }
    throw "No new Explorer window for $directory"
}

try {
    $source = (Get-Item -LiteralPath $env:KD_SRC).FullName
    if ($env:KD_BATCH) {
        $names = $env:KD_BATCH.Split(';')
        $view = Open-View $source
    } else {
        $names = @([IO.Path]::GetFileName($source))
        $view = Open-View ([IO.Path]::GetDirectoryName($source))
    }
    $flags = 5 # SVSI_SELECT | SVSI_DESELECTOTHERS
    foreach ($name in $names) {
        if ($name -ne [IO.Path]::GetFileName($name)) { throw 'Invalid fixture name' }
        $item = $view.Folder.ParseName($name)
        if (!$item) { throw "Explorer cannot see $name" }
        $view.SelectItem($item, $flags)
        $flags = 1
    }
    $selection = $view.SelectedItems()
    if ($selection.Count -ne $names.Count) { throw 'Explorer selection incomplete' }
    foreach ($entry in $selection) {
        if ($names -notcontains [IO.Path]::GetFileName($entry.Path)) { throw 'Unexpected selection' }
    }
    if ($env:KD_ACTION -eq 'rename') {
        if ($env:KD_DEST -ne [IO.Path]::GetFileName($env:KD_DEST)) { throw 'Invalid rename' }
        $item.Name = $env:KD_DEST
    } else {
        $target = Open-View (Get-Item -LiteralPath $env:KD_DEST).FullName
        # Silent, no confirmation (replace), no mkdir prompt, no error UI.
        # Shell operations are asynchronous; run.py verifies the full result.
        switch ($env:KD_ACTION) {
            'copy' { $target.Folder.CopyHere($selection, 0x614) }
            'move' { $target.Folder.MoveHere($selection, 0x614) }
            default { throw 'Unsupported Explorer operation' }
        }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        foreach ($name in $names) {
            while (!$target.Folder.ParseName($name)) {
                if ($timer.Elapsed.TotalSeconds -gt 20) { throw "Explorer did not create $name" }
                Start-Sleep -Milliseconds 150
            }
        }
    }
} finally {
    foreach ($window in $owned) {
        if ($window.Document.Folder.Self.Path -like "$PWD\*") { $window.Quit() }
    }
}
