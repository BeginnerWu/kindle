# fetch-sample.ps1 — grab real API responses for the HTML layout work (P1).
#
# Runs on the Windows machine that can reach the 轻阅读 server:
#
#   powershell -ExecutionPolicy Bypass -File tools\fetch-sample.ps1 `
#       -Server http://192.168.1.10:8000 -User yourname
#
# Output: docs\samples\<bookId>\ with
#   toc.sse.txt   raw SSE body of /toc?stream=true
#   toc.json      the `complete` event, pretty-printed
#   chapter0.html the HTML of the first chapter
#   progress.json the current reading progress
#   books.json    the bookshelf listing
#
# Nothing is uploaded; the files are plain text you can review and redact
# (they contain your books' text, so check before committing them).

param(
    [Parameter(Mandatory = $true)] [string] $Server,
    [Parameter(Mandatory = $true)] [string] $User,
    [string] $Password,
    [int] $BookId = 0,
    [int] $ChapterIndex = 0,
    [string] $OutDir = 'docs\samples'
)

$ErrorActionPreference = 'Stop'

function Normalize-Server([string] $s) {
    $s = $s.Trim()
    if ($s -notmatch '^https?://') { $s = 'http://' + $s }
    return $s.TrimEnd('/')
}

function Save-Utf8([string] $path, [string] $text) {
    $dir = Split-Path -Parent $path
    if ($dir) { New-Item -ItemType Directory -Force $dir | Out-Null }
    [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding($false)))
}

function Get-Text([string] $url, [hashtable] $headers) {
    $r = Invoke-WebRequest -Uri $url -Headers $headers -UseBasicParsing -TimeoutSec 60
    return [Text.Encoding]::UTF8.GetString($r.RawContentStream.ToArray())
}

$Server = Normalize-Server $Server

if (-not $Password) {
    $sec = Read-Host -AsSecureString "password for $User"
    $Password = [Runtime.InteropServices.Marshal]::PtrToStringAuto(
        [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec))
}

Write-Host "login -> $Server" -ForegroundColor Cyan
$loginBody = @{ username = $User; password = $Password } | ConvertTo-Json -Compress
$login = Invoke-RestMethod -Method Post -Uri "$Server/api/auth/login" `
    -ContentType 'application/json' -Body $loginBody -TimeoutSec 30
$token = $login.token
if (-not $token) { throw "login returned no token: $($login | ConvertTo-Json -Compress)" }
Write-Host "token acquired" -ForegroundColor Green

$headers = @{ Authorization = "Bearer $token"; Accept = 'application/json' }

Write-Host 'fetching bookshelf' -ForegroundColor Cyan
$booksRaw = Get-Text "$Server/api/books?in_bookshelf=1&limit=1000" $headers
$books = $booksRaw | ConvertFrom-Json
$list = if ($books -is [array]) { $books } elseif ($books.books) { $books.books } else { @($books) }
Write-Host ("bookshelf: {0} book(s)" -f $list.Count)

if ($BookId -eq 0) {
    $pick = $list | Where-Object { $_.id } | Select-Object -First 1
    if (-not $pick) { throw 'bookshelf is empty; pass -BookId explicitly' }
    $BookId = [int]$pick.id
}

$dir = Join-Path $OutDir $BookId
Save-Utf8 (Join-Path $dir 'books.json') ($booksRaw | ConvertFrom-Json | ConvertTo-Json -Depth 8)

Write-Host "book $BookId: detail" -ForegroundColor Cyan
try {
    $detail = Get-Text "$Server/api/books/$BookId/detail" $headers
    Save-Utf8 (Join-Path $dir 'detail.json') $detail
} catch {
    Write-Warning "detail failed: $($_.Exception.Message)"
}

Write-Host "book $BookId: toc (SSE)" -ForegroundColor Cyan
$sse = Get-Text "$Server/api/books/$BookId/toc?stream=true" $headers
Save-Utf8 (Join-Path $dir 'toc.sse.txt') $sse

$toc = $null
foreach ($block in ($sse -split "`n`n")) {
    $payload = ($block -split "`n" | Where-Object { $_ -like 'data:*' }) -join "`n"
    if (-not $payload) { continue }
    $json = $payload.Substring(5).Trim()
    if (-not $json) { continue }
    try { $evt = $json | ConvertFrom-Json } catch { continue }
    if ($evt.type -eq 'complete') { $toc = $evt }
    if ($evt.type -eq 'error') { throw "server toc error: $($evt.error)" }
}

if ($toc) {
    Save-Utf8 (Join-Path $dir 'toc.json') ($toc | ConvertTo-Json -Depth 8)
    Write-Host ("format={0} chapters={1} total_lines={2}" -f `
        $toc.format, @($toc.toc).Count, $toc.total_lines) -ForegroundColor Green
} else {
    Write-Warning 'no complete event in the SSE stream; see toc.sse.txt'
}

$entry = $null
if ($toc -and $toc.toc -and @($toc.toc).Count -gt $ChapterIndex) { $entry = @($toc.toc)[$ChapterIndex] }

$q = ''
if ($entry -and $entry.href) {
    $q = '?href=' + [Uri]::EscapeDataString([string]$entry.href)
} elseif ($toc) {
    $start = 0
    if ($entry -and $null -ne $entry.line) { $start = [int]$entry.line }
    $next = 0
    if ($toc.toc -and @($toc.toc).Count -gt ($ChapterIndex + 1)) {
        $nextEntry = @($toc.toc)[$ChapterIndex + 1]
        if ($null -ne $nextEntry.line) { $next = [int]$nextEntry.line }
    }
    if ($next -le $start) { $next = [int]$toc.total_lines }
    $q = "?start=$start&end=$next"
}

Write-Host "book $BookId: chapter $ChapterIndex$q" -ForegroundColor Cyan
$chapter = Get-Text "$Server/api/books/$BookId/chapter/$ChapterIndex$q" $headers
$resp = $chapter | ConvertFrom-Json
$content = [string]$resp.content
Save-Utf8 (Join-Path $dir "chapter$ChapterIndex.html") $content
Save-Utf8 (Join-Path $dir "chapter$ChapterIndex.raw.json") $chapter
Write-Host ("chapter html: {0} chars" -f $content.Length) -ForegroundColor Green

$sample = $content.Substring(0, [Math]::Min(400, $content.Length))
Write-Host '--- first 400 chars ---'
Write-Host $sample

Write-Host "book $BookId: progress" -ForegroundColor Cyan
try {
    $prog = Get-Text "$Server/api/books/$BookId/progress" $headers
    Save-Utf8 (Join-Path $dir 'progress.json') $prog
} catch {
    Write-Warning "progress failed: $($_.Exception.Message)"
}

Write-Host ''
Write-Host "saved to $dir" -ForegroundColor Green
Write-Host 'Review the files for personal data before committing them.' -ForegroundColor Yellow
