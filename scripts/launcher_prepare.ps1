# The setup step of recomplauncher.json: builds the game from the player's disc image without a window or a question.
# "Splashdown.cmd --prepare --game=<image>" starts it, with the image in SPLASHDOWN_ISO; without one it builds again from the copy it kept.
# It does what "Build Splashdown.cmd" does (scripts/splashdown.sh), with the bash of tools\portable, so Git need not be installed, and
#   - prints "progress <0..1> <text>" lines, and "wrong-input game <reason>" for an image that is not the right one;
#   - downloads the build tools only with --fetch-tools, the tick on the setup screen;
#   - keeps the image in games\splashdown2\disc.iso (a hard link, or a copy when it is on another drive): the game reads films from it;
#   - writes build\native-splashdown2\ready.txt last. It names the sources and the image, so a build that is current is not made again.
# Plain ASCII only (PowerShell 5.1 reads a file without a byte order mark in the ANSI code page).
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$ProgressPreference = 'SilentlyContinue'
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root
[Environment]::CurrentDirectory = $root
$game = Join-Path $root 'games\splashdown2'
$disc = Join-Path $game 'disc.iso'
$ready = Join-Path $root 'build\native-splashdown2\ready.txt'
$exe = Join-Path $root 'build\native-splashdown2\ps2run.exe'
$toured = Join-Path $game 'toured.txt'
$extracted = Join-Path $game 'files-done.txt'
$portable = Join-Path $root 'tools\portable'
$powershell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$utf8 = New-Object Text.UTF8Encoding($false)
$out = New-Object IO.StreamWriter([Console]::OpenStandardOutput(), $utf8)
$out.AutoFlush = $true

# --- what the launcher reads -------------------------------------------------------------------------------------------------
$script:at = 0.0
function Progress([double]$value, [string]$text) {
    $script:at = [Math]::Max($script:at, [Math]::Min($value, 1.0))
    $out.WriteLine('progress ' + $script:at.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture) + ' ' + $text)
}
function Stop-Setup([string]$text) { $out.WriteLine($text); exit 1 }
function Refuse-Copy([string]$text) { $out.WriteLine("wrong-input game $text"); exit 1 }

# A stage goes from one share of the bar to the next; inside it the bar follows the time the stage took on the PC it was measured on.
$script:stage = @{ From = 0.0; To = 0.0; Seconds = 1; Text = ''; Clock = [Diagnostics.Stopwatch]::StartNew() }
function Enter-Stage([double]$from, [double]$to, [int]$seconds, [string]$text) {
    $script:stage = @{ From = $from; To = $to; Seconds = $seconds; Text = $text; Clock = [Diagnostics.Stopwatch]::StartNew() }
    Progress $from $text
}
function Tick {
    $s = $script:stage
    $part = 1 - [Math]::Exp(-$s.Clock.Elapsed.TotalSeconds / $s.Seconds)
    Progress ($s.From + ($s.To - $s.From) * $part) $s.Text
}

# Runs a program without a window, passes its output on and hands every line to $each. Returns the exit code.
function Run([string]$program, [string]$arguments, [scriptblock]$each) {
    $info = New-Object Diagnostics.ProcessStartInfo($program, $arguments)
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardInput = $true
    $info.StandardOutputEncoding = $utf8
    $info.WorkingDirectory = $root
    $process = [Diagnostics.Process]::Start($info)
    $process.StandardInput.Close()
    $read = $process.StandardOutput.ReadLineAsync()
    while ($true) {
        if (-not $read.Wait(10000)) { Tick; continue }
        $line = $read.Result
        if ($null -eq $line) { break }
        if (-not $line.StartsWith('@app ')) { $out.WriteLine($line) }
        if ($each) { & $each $line }
        $read = $process.StandardOutput.ReadLineAsync()
    }
    $process.WaitForExit()
    return $process.ExitCode
}
function Bash([string]$command, [scriptblock]$each) {
    Run (Join-Path $portable 'mingit\usr\bin\bash.exe') "-c `"exec 2>&1; $($command.Replace('"', '\"'))`"" $each
}

# --- is the build current? ---------------------------------------------------------------------------------------------------
# One SHA-256 over everything the build is made from: a release that changes none of it needs no new build.
function Get-SourceHash {
    $files = @('CMakeLists.txt', 'assets\icon.ico' | ForEach-Object { Get-Item -LiteralPath (Join-Path $root $_) })
    foreach ($folder in 'recomp', 'runtime', 'host', 'port', 'pcsx2-gs', 'cmake', 'scripts', 'tools\ps2_disc_toolkit') {
        $files += @(Get-ChildItem -LiteralPath (Join-Path $root $folder) -Recurse -File |
            Where-Object { $_.Extension -notin '.md', '.pyc' -and $_.Name -ne 'progress.json' })
    }
    $names = [string[]]@($files | ForEach-Object { $_.FullName })
    [Array]::Sort($names, [StringComparer]::OrdinalIgnoreCase)
    $sha = [Security.Cryptography.SHA256]::Create()
    foreach ($name in $names) {
        foreach ($bytes in $utf8.GetBytes($name.Substring($root.Length)), [IO.File]::ReadAllBytes($name)) {
            [void]$sha.TransformBlock($bytes, 0, $bytes.Length, $null, 0)
        }
    }
    [void]$sha.TransformFinalBlock([byte[]]@(), 0, 0)
    [BitConverter]::ToString($sha.Hash).Replace('-', '').ToLower()
}
function Get-Hash([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }

# Everything this step starts goes into a job that ends with it. The launcher's Cancel ends the process tree, but the programs bash
# starts are not in that tree any more: a game left behind would keep ps2run.exe locked and the next build could not write it.
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SetupJob {
    [StructLayout(LayoutKind.Sequential)] struct Limits {   // JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        public long ProcessTime, JobTime; public uint Flags; public UIntPtr MinSet, MaxSet; public uint Active; public UIntPtr Affinity;
        public uint Priority, Scheduling; public ulong R0, R1, R2, R3, R4, R5; public UIntPtr M0, M1, M2, M3;
    }
    [DllImport("kernel32.dll")] static extern IntPtr CreateJobObject(IntPtr security, IntPtr name);
    [DllImport("kernel32.dll")] static extern bool SetInformationJobObject(IntPtr job, int kind, ref Limits limits, int size);
    [DllImport("kernel32.dll")] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    public static bool Start() {
        IntPtr job = CreateJobObject(IntPtr.Zero, IntPtr.Zero);   // never closed: Windows does it when this process ends
        Limits limits = new Limits(); limits.Flags = 0x2000;      // kill on job close
        return SetInformationJobObject(job, 9, ref limits, Marshal.SizeOf(limits)) && AssignProcessToJobObject(job, GetCurrentProcess());
    }
}
'@

try {
    $source = $null
    if ($env:SPLASHDOWN_ISO) {
        if (-not (Test-Path -LiteralPath $env:SPLASHDOWN_ISO -PathType Leaf)) { Refuse-Copy 'That file is not there any more. Choose your disc image again.' }
        $source = Get-Item -LiteralPath $env:SPLASHDOWN_ISO
        if ($source.Extension -notin '.iso', '.chd') { Refuse-Copy 'Choose a disc image that ends in .iso or .chd.' }
    }
    elseif (-not (Test-Path -LiteralPath $disc)) { Refuse-Copy 'The disc image this game was built from is gone. Choose your disc image again.' }

    Progress 0 'Checking what is already built'
    $sources = Get-SourceHash
    $have = @{ sources = ''; image = '' }
    if (Test-Path -LiteralPath $ready) {
        foreach ($line in Get-Content -LiteralPath $ready) { $name, $value = $line -split '=', 2; $have[$name] = $value }
    }
    $image = if ($source) { "$($source.Length) $($source.LastWriteTimeUtc.Ticks)" } else { $have.image }
    # the same image under another date is not a new one
    $same_image = (Test-Path -LiteralPath $disc) -and ((-not $source) -or ($image -eq $have.image) -or
        ($source.Extension -eq '.iso' -and $source.Length -eq (Get-Item -LiteralPath $disc).Length -and (Get-Hash $source.FullName) -eq (Get-Hash $disc)))
    if ($same_image -and $have.sources -eq $sources -and (Test-Path -LiteralPath $exe)) { Progress 1 'Already built'; exit 0 }

    if (@(Get-Process -Name ps2run -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe }).Count) {
        Stop-Setup 'The game is still running. Close it, then set it up again.'
    }
    if (-not [SetupJob]::Start()) { $out.WriteLine('no job object: a cancelled setup may leave programs running') }

    # --- what a cancelled run left -------------------------------------------------------------------------------------------
    foreach ($left in $ready, "$disc.part") { if (Test-Path -LiteralPath $left) { Remove-Item -LiteralPath $left -Force } }
    if (Test-Path -LiteralPath (Join-Path $root 'build')) {
        Get-ChildItem -LiteralPath (Join-Path $root 'build') -Directory -Filter '*.lock' | Remove-Item -Recurse -Force
    }
    if (-not $same_image) {
        foreach ($old in 'disc.iso', 'files-done.txt', 'toured.txt') {
            $path = Join-Path $game $old
            if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
        }
    }
    if (-not (Test-Path -LiteralPath $extracted) -and (Test-Path -LiteralPath (Join-Path $game 'files'))) {
        Remove-Item -LiteralPath (Join-Path $game 'files') -Recurse -Force
    }

    # --- the tools ---------------------------------------------------------------------------------------------------------------
    Enter-Stage 0.01 0.10 60 'Getting the build tools (about 350 MB, only the first time)'
    $script_file = Join-Path $PSScriptRoot 'portable.ps1'
    $check = Run $powershell "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$script_file`" -Check" $null
    $translator = Test-Path -LiteralPath (Join-Path $root 'build\tools\eerecomp.exe')
    if (($check -ne 0 -or -not $translator) -and $env:SPLASHDOWN_FETCH -ne '1') {
        Stop-Setup 'The build tools are not here yet. Tick "Download the build tools" and set the game up again.'
    }
    if ($check -ne 0 -or -not (Test-Path -LiteralPath (Join-Path $portable 'env.ps1'))) {
        $code = Run $powershell "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$script_file`" -ForApp" {
            param($line)
            if ($line -match '^@app download (\d+) (\d+)') {
                $script:stage.Text = 'Downloading the build tools: {0} of {1} MB' -f [int]($Matches[1] / 1MB), [int]($Matches[2] / 1MB)
                Tick
            }
        }
        if ($code -ne 0) { Stop-Setup 'The build tools could not be downloaded. Check the internet connection and the free disk space, then set the game up again.' }
    }
    # only the portable tools and Windows on the PATH, and none of the PC's own compiler settings
    & (Join-Path $portable 'env.ps1') -Quiet -Keep RECOMPLAUNCHER, SPLASHDOWN_ISO, SPLASHDOWN_TOUR, SPLASHDOWN_TOUR_JOBS, PS2_JOBS
    if (-not $translator) {
        Enter-Stage 0.10 0.14 30 'Building the translator'
        if ((Bash 'bash scripts/setup.sh --native-only' $null) -ne 0) { Stop-Setup 'The build tools could not be set up. The lines above say why.' }
    }

    # --- the player's copy -------------------------------------------------------------------------------------------------------
    if (-not $same_image) {
        Enter-Stage 0.14 0.16 60 'Reading your disc image'
        New-Item -ItemType Directory -Force -Path $game | Out-Null
        if ($source.Extension -eq '.chd') {
            $code = Bash 'ninja -C build/tools chdunpack; python -X utf8 -I scripts/chd.py iso "$SPLASHDOWN_ISO" games/splashdown2/disc.iso.part' $null
            if ($code -ne 0) { Refuse-Copy 'This .chd file cannot be read. It may be damaged: choose another copy.' }
        }
        else {
            try { New-Item -ItemType HardLink -Path "$disc.part" -Target $source.FullName | Out-Null }
            catch { Copy-Item -LiteralPath $source.FullName -Destination "$disc.part" }
        }
        # the name of the program on the disc says which game and which country it is
        $check = 'build/launcher-check'
        [void](Bash "rm -rf $check; mkdir -p $check; python -X utf8 -I scripts/disc.py extract games/splashdown2/disc.iso.part $check SYSTEM.CNF" $null)
        $names = ''
        if (Test-Path -LiteralPath "$check\SYSTEM.CNF") { $names = [string](Get-Content -LiteralPath "$check\SYSTEM.CNF" -Raw) }
        if ($names -notmatch 'SLUS_206\.86') {
            Remove-Item -LiteralPath "$disc.part" -Force -ErrorAction SilentlyContinue
            if ($names -match '([A-Z]{4})_(\d{3})\.(\d{2})') { Refuse-Copy "This is another disc ($($Matches[1])-$($Matches[2])$($Matches[3])). The port needs the USA release, SLUS-20686." }
            Refuse-Copy 'This is not a PlayStation 2 disc image. Choose your copy of the USA release, SLUS-20686.'
        }
        Move-Item -LiteralPath "$disc.part" -Destination $disc
    }

    # --- the build ---------------------------------------------------------------------------------------------------------------
    # The tour only finds which vector programs the courses use. What it found stays in games\splashdown2\vu1, so an update does not repeat it.
    $tour_hash = Get-Hash (Join-Path $PSScriptRoot 'splashdown_tour.sh')
    if ((Test-Path -LiteralPath $toured) -and ((Get-Content -LiteralPath $toured -Raw).Trim() -eq $tour_hash)) { $env:SPLASHDOWN_TOUR = '0' }
    $short = $env:SPLASHDOWN_TOUR -eq '0'
    $script:builds = 0
    $code = Bash 'bash scripts/splashdown.sh games/splashdown2/disc.iso' {
        param($line)
        if ($line -like '== 4/6*') { Enter-Stage 0.16 0.20 60 'Translating the game' }
        elseif ($line -like '== `[4/6`]*' -and $script:builds -eq 0) { $script:builds = 1; Enter-Stage 0.20 $(if ($short) { 0.80 } else { 0.42 }) 240 'Building the game' }
        elseif ($line -like '`[port`] testing round*') { Enter-Stage $script:at $(if ($short) { 0.90 } else { 0.46 }) 90 'The game plays by itself to find the code it uses' }
        elseif ($line -like '== 6/6*') {
            Set-Content -LiteralPath $extracted -Value 'done'
            if (-not $short) { Enter-Stage 0.47 0.66 400 'A tour of the courses to find what they need (1 of 2)' }
        }
        elseif ($line -like '`[tour`]*new vector programs*') {
            if ($script:builds -eq 1) { $script:builds = 2; Enter-Stage 0.66 0.72 120 'Building in what the tour found (1 of 2)' }
            else { $script:builds = 4; Enter-Stage 0.94 0.99 60 'Building in what the tour found (2 of 2)' }
        }
        elseif ($line -like 'Play it natively:*' -and $script:builds -eq 2) { $script:builds = 3; Enter-Stage 0.72 0.94 400 'A tour of the courses to find what they need (2 of 2)' }
    }
    if ($code -ne 0 -or -not (Test-Path -LiteralPath $exe)) { Stop-Setup "The build stopped while: $($script:stage.Text). The lines above say why." }
    if (-not $short) { Set-Content -LiteralPath $toured -Value $tour_hash }
    Set-Content -LiteralPath $ready -Value "sources=$sources", "image=$image"
    Progress 1 'Ready to play'
    exit 0
}
catch { Stop-Setup "The setup step stopped: $($_.Exception.Message)" }
