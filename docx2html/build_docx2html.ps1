param(
    [string]$Root,
    [string]$Gcc,
    [string]$Here
)

# Normalize paths - remove trailing backslashes
$Root = $Root.TrimEnd('\')
$Here = $Here.TrimEnd('\')

$ErrorActionPreference = 'Stop'

$Obj     = Join-Path $Here 'obj'
$outDll  = Join-Path $Root 'docx2html.dll'
$outLib  = Join-Path $Root 'libdocx2html.a'
$defFile = Join-Path $Here 'docx2html.def'
$stamp   = Join-Path $Obj 'flags.txt'

if (-not (Test-Path $Obj)) { New-Item -ItemType Directory -Path $Obj -Force | Out-Null }

# Flag fisse di questa build: se cambiano, tutti gli oggetti vanno rifatti.
$compileFlags = @('-Wall', '-Os', '-DDOCX2HTML_BUILD_DLL',
                  "-I$Here", "-I$(Join-Path $Root 'main_include')")
$flagsKey = ($compileFlags -join ' ')

$forceAll = $true
if ((Test-Path $stamp) -and ((Get-Content $stamp -Raw).Trim() -eq $flagsKey)) {
    $forceAll = $false
}

# Sorgenti + header da cui dipendono (per il controllo incrementale).
# NB: a differenza di build_litedocx.ps1, qui contano anche gli header,
# cosi' una modifica a un .h ricompila esattamente i file dipendenti.
$mi = Join-Path $Root 'main_include'
$sources = @(
    @{ src = (Join-Path $Here 'dh_api.c');          deps = @((Join-Path $Here 'docx2html_c.h'), (Join-Path $mi 'docx.h')) },
    @{ src = (Join-Path $mi 'docx.c');              deps = @((Join-Path $mi 'docx.h'), (Join-Path $mi 'htmlbuf.h'), (Join-Path $mi 'wml.h'), (Join-Path $mi 'zip.h'), (Join-Path $mi 'css.h')) },
    @{ src = (Join-Path $mi 'htmlbuf.c');           deps = @((Join-Path $mi 'htmlbuf.h'), (Join-Path $mi 'xmlbuf.h')) },
    @{ src = (Join-Path $mi 'wml.c');               deps = @((Join-Path $mi 'wml.h'), (Join-Path $mi 'xmlbuf.h'), (Join-Path $mi 'htmlbuf.h'), (Join-Path $mi 'zip.h')) },
    @{ src = (Join-Path $mi 'xmlbuf.c');            deps = @((Join-Path $mi 'xmlbuf.h')) },
    @{ src = (Join-Path $mi 'css.c');               deps = @((Join-Path $mi 'css.h')) },
    @{ src = (Join-Path $mi 'zip.c');               deps = @((Join-Path $mi 'zip.h'), (Join-Path $mi 'puff.h')) },
    @{ src = (Join-Path $mi 'inflate.c');           deps = @((Join-Path $mi 'puff.h')) }
)

function Newest-Time($paths) {
    $t = $null
    foreach ($p in $paths) {
        if (Test-Path $p) {
            $pt = (Get-Item $p).LastWriteTime
            if ($null -eq $t -or $pt -gt $t) { $t = $pt }
        }
    }
    return $t
}

$objs = @()
$anyCompiled = $false
Write-Host "[1/2] Compilazione oggetti docx2html (incrementale)..."
foreach ($s in $sources) {
    $src = $s.src
    if (-not (Test-Path $src)) {
        Write-Host "ERRORE: sorgente non trovata: $src"
        exit 1
    }
    $dst = Join-Path $Obj ((Split-Path $src -Leaf) -replace '\.c$', '.o')
    $objs += $dst

    $need = $forceAll
    if (-not $need) {
        if (-not (Test-Path $dst)) {
            $need = $true
        } else {
            $dstTime = (Get-Item $dst).LastWriteTime
            $srcNewest = Newest-Time (@($src) + $s.deps)
            if ($srcNewest -and $srcNewest -gt $dstTime) { $need = $true }
        }
    }

    if (-not $need) {
        Write-Host "  $((Split-Path $src -Leaf)) ... gia aggiornato"
        continue
    }
    Write-Host "  Compilazione $((Split-Path $src -Leaf)) ..."
    & $Gcc @compileFlags -c $src -o $dst
    if ($LASTEXITCODE -ne 0) { exit 1 }
    $anyCompiled = $true
}
Set-Content -Path $stamp -Value $flagsKey -NoNewline

# Link solo se serve: oggetto ricompilato, DLL/import lib assenti o piu'
# vecchie di oggetti/.def. Altrimenti la DLL viene riusata cosi' com'e'.
$needLink = $anyCompiled
if (-not $needLink) {
    if (-not (Test-Path $outDll) -or -not (Test-Path $outLib)) {
        $needLink = $true
    } else {
        $dllTime = (Get-Item $outDll).LastWriteTime
        $objNewest = Newest-Time $objs
        $defTime = (Get-Item $defFile).LastWriteTime
        if (($objNewest -and $objNewest -gt $dllTime) -or $defTime -gt $dllTime) {
            $needLink = $true
        }
    }
}

Write-Host "[2/2] Link docx2html.dll..."
if (-not $needLink) {
    Write-Host "[OK] docx2html.dll gia aggiornata, riusata cosi' com'e'"
    exit 0
}
& $Gcc -shared -s -static-libgcc -o $outDll @objs $defFile "-Wl,--out-implib=$outLib"
if ($LASTEXITCODE -ne 0) { exit 1 }
Write-Host "[OK] Creato $outDll (+ $outLib)"
