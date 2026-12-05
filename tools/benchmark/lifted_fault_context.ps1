# Use a Windows x64 clang++ and both MinGW GCC guest compilers. Both
# lifters must already be built. Link every variant to the same runtime.
param(
    [Parameter(Mandatory)] [string] $BaselineLifter,
    [Parameter(Mandatory)] [string] $Build,
    [Parameter(Mandatory)] [string] $GuestCompiler32,
    [Parameter(Mandatory)] [string] $GuestCompiler64,
    [Parameter(Mandatory)] [string] $Output,
    [ValidateRange(1, 1000)] [int] $Samples = 7
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path "$PSScriptRoot/../..").Path
$Build = (Resolve-Path $Build).Path
$BaselineLifter = (Resolve-Path $BaselineLifter).Path
New-Item -Force -ItemType Directory $Output | Out-Null
$Output = (Resolve-Path $Output).Path
$env:PATH = "$Build/bin;$(Split-Path $GuestCompiler64);$(Split-Path $GuestCompiler32);$env:PATH"

function Check-Exit([string] $stage) {
    if ($LASTEXITCODE -ne 0) { throw "$stage failed (exit $LASTEXITCODE)" }
}

$kernels = 'contiguous', 'chase', 'arithmetic', 'sse', 'x87', 'calls'
foreach ($bits in 32, 64) {
    $dir = "$Output/pe$bits"
    New-Item -Force -ItemType Directory "$dir/symbols" | Out-Null
    $compiler = if ($bits -eq 32) { $GuestCompiler32 } else { $GuestCompiler64 }
    $entry = if ($bits -eq 32) { '_entry' } else { 'entry' }
    & $compiler -O2 -nostdlib -msse2 -fno-tree-vectorize -fno-stack-protector `
        "-Wl,--entry,$entry" '-Wl,--subsystem,console' "$PSScriptRoot/lifted_fault_context.c" `
        -lkernel32 -o "$dir/bench.exe"
    Check-Exit 'guest compilation'
    foreach ($file in 'functions', 'exports', 'jumptables') {
        Set-Content "$dir/symbols/$file.tsv" 'header'
    }
    Set-Content "$dir/empty.manifest" ''
    $native = & "$dir/bench.exe"
    if ($LASTEXITCODE -ne 42) { throw "native PE$bits did not exit with 42" }
    Set-Content "$dir/native.txt" $native
    $guestSymbols = @{}
    foreach ($symbol in (& llvm-nm "$dir/bench.exe")) {
        if ($symbol -match '^([a-f0-9]+) T _?(\w+)$') {
            $guestSymbols[$Matches[2]] = $Matches[1].TrimStart('0').ToUpperInvariant()
        }
    }

    $modes = @('baseline', 'precise')
    if ($bits -eq 32) { $modes += 'fast' }
    foreach ($mode in $modes) {
        $variant = "$dir/$mode"
        $lifter = if ($mode -eq 'baseline') { $BaselineLifter } else { "$Build/bin/recomp_lift.exe" }
        $liftArgs = if ($mode -eq 'fast') { @('--fault-context', 'fast') } else { @() }
        $oldPath = $env:PATH
        $env:PATH = "$(Split-Path $lifter);$oldPath"
        & $lifter --exe "$dir/bench.exe" --symbols "$dir/symbols" --manifest "$dir/empty.manifest" `
            --only entry --out $variant @liftArgs > "$dir/$mode-lift.txt"
        Check-Exit "$mode lift"
        $env:PATH = $oldPath

        $generated = "$variant/gen_000.cpp"
        if (($bits -eq 64 -and $mode -ne 'baseline') -or $mode -eq 'fast') {
            if (Select-String -Quiet -Path $generated -Pattern 'c\.fault_|atomic_signal_fence') {
                throw "Unexpected snapshot in PE$bits/$mode"
            }
        }
        $flags = @('-std=c++20', '-O2', '-fno-strict-aliasing', '-ffp-contract=off',
                   '-fno-fast-math', "-I$source/src")
        & clang++ @flags -Rpass=loop-vectorize -Rpass-missed=loop-vectorize -S `
            $generated -o "$variant/host.s" 2> "$variant/vectorization.txt"
        Check-Exit 'host assembly'
        & clang++ @flags -c $generated -o "$variant/guest.obj"
        Check-Exit 'host object'
        & llvm-objdump --disassemble "$variant/guest.obj" > "$variant/host.disassembly.txt"
        Check-Exit 'host disassembly'
        $counts = @{}
        $function = ''
        foreach ($line in (Get-Content "$variant/host.disassembly.txt")) {
            if ($line -match '^[a-f0-9]+ <[^>]+>:$') {
                $function = ''
                if ($line -match 'f_([a-f0-9]+)ERNS_3CtxE>:$') {
                    $function = $Matches[1].TrimStart('0').ToUpperInvariant()
                    $counts[$function] = 0
                }
            } elseif ($function -and $line -match '^\s+[a-f0-9]+:\s+(?:[a-f0-9]{2} )+\s+\S') {
                ++$counts[$function]
            }
        }
        $instructionRows = foreach ($kernel in ($kernels + 'step')) {
            $address = $guestSymbols[$kernel]
            if (!$address -or !$counts.ContainsKey($address)) {
                throw "Cannot locate PE$bits/$mode/$kernel in host disassembly"
            }
            [pscustomobject]@{ Kernel = $kernel; StaticHostInstructions = $counts[$address] }
        }
        $instructionRows | Export-Csv "$variant/instructions.csv"
        & clang++ @flags "$PSScriptRoot/lifted_fault_context_launcher.cpp" `
            "$variant/guest.obj" "$variant/table.cpp" "$source/src/runtime/lifted_table.cpp" `
            "$Build/lib/librecomp_runtime.dll.a" "$Build/lib/librecomp_x87.dll.a" `
            -o "$variant/bench_lifted.exe"
        Check-Exit 'launcher'
    }

    $expected = @{}
    foreach ($line in $native) {
        if ($line -match '^(\w+) [a-f0-9]{16} [a-f0-9]{16} ([a-f0-9]{16})$') {
            $expected[$Matches[1]] = $Matches[2]
        }
    }
    $rows = foreach ($sample in 0..$Samples) {
        $order = $modes.Clone()
        if ($sample % 2) { [array]::Reverse($order) }
        foreach ($mode in $order) {
            $stderr = "$dir/$mode/last-run.stderr.txt"
            $lines = & "$dir/$mode/bench_lifted.exe" "$dir/bench.exe" 2> $stderr
            if ($LASTEXITCODE -ne 42) {
                Get-Content $stderr
                throw "lifted PE$bits/$mode did not exit with 42"
            }
            $observed = @{}
            foreach ($line in $lines) {
                if ($line -notmatch '^(\w+) ([a-f0-9]{16}) ([a-f0-9]{16}) ([a-f0-9]{16})$') { continue }
                $kernel = $Matches[1]
                if ($expected[$kernel] -ne $Matches[4]) { throw "Bad PE$bits/$mode/$kernel result" }
                $observed[$kernel] = $true
                if ($sample -ne 0) {
                    [pscustomobject]@{
                        Mode = $mode; Kernel = $kernel; Sample = $sample
                        Milliseconds = 1000.0 * [Convert]::ToUInt64($Matches[2], 16) /
                            [Convert]::ToUInt64($Matches[3], 16)
                    }
                }
            }
            foreach ($kernel in $kernels) {
                if (!$observed[$kernel]) { throw "No PE$bits/$mode/$kernel result" }
            }
        }
    }
    $rows | Export-Csv "$dir/samples.csv"
    "PE$bits median timings (ms):"
    $rows | Group-Object Mode, Kernel | ForEach-Object {
        $values = @($_.Group.Milliseconds | Sort-Object)
        $mid = [int][math]::Floor($values.Count / 2)
        $median = if ($values.Count % 2) { $values[$mid] } else { ($values[$mid - 1] + $values[$mid]) / 2 }
        '{0,-22} {1,10:F3}' -f $_.Name, $median
    }
}
