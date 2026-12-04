<#
.SYNOPSIS
  Convert K&R/compact C style to strict Allman brace style.
.DESCRIPTION
  Multi-pass line-by-line transformer that fixes:
    - FUNC-K&R:          type func(...) {           → )\n{
    - K&R-BRACE:         if/while/for/switch (...) { → )\n{
    - CUDDLED-ELSE:      } else {                   → }\nelse\n{
    - CUDDLED-ELSE-IF:   } else if (...) {          → }\nelse if (...)\n{
    - SINGLE-LINE-BRACED: if (x) { stmt; }          → if (x)\n{\n    stmt;\n}
    - SINGLE-LINE:       if (x) stmt;               → if (x)\n{\n    stmt;\n}
    - BRACELESS:         if (x)\n    stmt;           → if (x)\n{\n    stmt;\n}
  Does NOT touch: struct/union/enum definitions, macros (#), array initializers.
.PARAMETER Path
  Path to the .c file to fix.
.PARAMETER DryRun
  If set, print changes but don't write.
#>
param(
    [Parameter(Mandatory)][string]$Path,
    [switch]$DryRun
)

$lines = [System.IO.File]::ReadAllLines($Path)
$out = [System.Collections.Generic.List[string]]::new()
$changes = 0

function Get-Indent([string]$line) {
    if ($line -match '^(\s*)') { return $Matches[1] }
    return ''
}

function Find-BalancedCloseParen([string]$text, [int]$startIdx) {
    $depth = 0
    for ($j = $startIdx; $j -lt $text.Length; $j++) {
        $ch = $text[$j]
        if ($ch -eq '(') { $depth++ }
        elseif ($ch -eq ')') {
            $depth--
            if ($depth -eq 0) { return $j }
        }
    }
    return -1
}

$inBlockComment = $false

for ($i = 0; $i -lt $lines.Count; $i++) {
    $raw = $lines[$i]
    $indent = Get-Indent $raw
    $body = $indent + '    '
    $trimmed = $raw.Trim()

    # Track block comments
    if ($inBlockComment) {
        $out.Add($raw)
        if ($trimmed -match '\*/') { $inBlockComment = $false }
        continue
    }
    if ($trimmed -match '^/\*' -and $trimmed -notmatch '\*/') {
        $inBlockComment = $true
        $out.Add($raw)
        continue
    }

    # Skip empty, preprocessor, pure-comment lines
    if ($trimmed -eq '' -or $trimmed.StartsWith('#') -or $trimmed.StartsWith('//') -or
        $trimmed.StartsWith('/*') -or $trimmed.StartsWith('*')) {
        $out.Add($raw)
        continue
    }

    # ─── CUDDLED } else if (...) { ───
    if ($trimmed -match '^\}\s*else\s+if\s*\(') {
        $firstOpen = $trimmed.IndexOf('(')
        $closeIdx = Find-BalancedCloseParen $trimmed $firstOpen
        if ($closeIdx -ge 0) {
            $elseStart = $trimmed.IndexOf('else')
            $condPart = $trimmed.Substring($elseStart, $closeIdx - $elseStart + 1)
            $after = $trimmed.Substring($closeIdx + 1).Trim()

            if ($after -eq '{') {
                $out.Add("${indent}}")
                $out.Add("${indent}$condPart")
                $out.Add("${indent}{")
                $changes++
                continue
            }
            if ($after -match '^\{(.+)\}\s*$') {
                $stmt = $Matches[1].Trim()
                $out.Add("${indent}}")
                $out.Add("${indent}$condPart")
                $out.Add("${indent}{")
                $out.Add("${body}$stmt")
                $out.Add("${indent}}")
                $changes++
                continue
            }
            if ($after -ne '' -and -not $after.StartsWith('{') -and -not $after.StartsWith('//')) {
                $out.Add("${indent}}")
                $out.Add("${indent}$condPart")
                $out.Add("${indent}{")
                $out.Add("${body}$after")
                $out.Add("${indent}}")
                $changes++
                continue
            }
            # bare } else if (...) — no { (next line has it probably)
            $out.Add("${indent}}")
            $out.Add("${indent}$condPart")
            $changes++
            continue
        }
    }

    # ─── CUDDLED } else { ───
    if ($trimmed -match '^\}\s*else\s*\{\s*$') {
        $out.Add("${indent}}")
        $out.Add("${indent}else")
        $out.Add("${indent}{")
        $changes++
        continue
    }

    # ─── CUDDLED } else stmt; ───
    if ($trimmed -match '^\}\s*else\s+(?!if\b|\{)(.+)$') {
        $stmt = $Matches[1]
        $out.Add("${indent}}")
        $out.Add("${indent}else")
        $out.Add("${indent}{")
        $out.Add("${body}$stmt")
        $out.Add("${indent}}")
        $changes++
        continue
    }

    # ─── CONTROL FLOW: keyword (...) { ───
    # Also matches: keyword (...) { stmt; }  and  keyword (...) stmt;
    $kwMatch = [regex]::Match($trimmed, '^(if|else\s+if|while|for|switch)\s*\(')
    if ($kwMatch.Success) {
        $kw = $kwMatch.Groups[1].Value
        $firstOpen = $trimmed.IndexOf('(')
        $closeIdx = Find-BalancedCloseParen $trimmed $firstOpen
        if ($closeIdx -ge 0) {
            $condWithParens = $trimmed.Substring($firstOpen, $closeIdx - $firstOpen + 1)
            $after = $trimmed.Substring($closeIdx + 1).Trim()

            # keyword (...) {
            if ($after -eq '{') {
                $out.Add("${indent}${kw} ${condWithParens}")
                $out.Add("${indent}{")
                $changes++
                continue
            }
            # keyword (...) { stmt; }
            if ($after -match '^\{(.+)\}\s*$') {
                $stmtInside = $Matches[1].Trim()
                $out.Add("${indent}${kw} ${condWithParens}")
                $out.Add("${indent}{")
                $out.Add("${body}${stmtInside}")
                $out.Add("${indent}}")
                $changes++
                continue
            }
            # keyword (...) stmt;  (braceless single-line, but NOT just the condition alone)
            if ($after -ne '' -and -not $after.StartsWith('{') -and -not $after.StartsWith('//') -and $after -match ';') {
                $out.Add("${indent}${kw} ${condWithParens}")
                $out.Add("${indent}{")
                $out.Add("${body}$after")
                $out.Add("${indent}}")
                $changes++
                continue
            }
        }
    }

    # ─── DO { ───
    if ($trimmed -match '^do\s*\{\s*$') {
        $out.Add("${indent}do")
        $out.Add("${indent}{")
        $changes++
        continue
    }
    # ─── } while (...); on one line with cuddled } ───
    # This is fine: `} while (cond);` — just needs the } on prev line

    # ─── FUNC-K&R: something ) { at end ───
    # Matches function definitions, NOT structs/typedefs/macros/control-flow
    if ($trimmed -match '\)\s*\{\s*$' -and
        $trimmed -notmatch '^(if|else|while|for|switch|do|struct|union|enum|typedef)\b' -and
        $trimmed -notmatch '^\}' -and
        $trimmed -notmatch '=\s*\{' -and
        $trimmed -notmatch '^#') {
        # Could be: type func(...) {  OR  type func(...) { stmt; }
        $braceIdx = $trimmed.LastIndexOf('{')
        $beforeBrace = $trimmed.Substring(0, $braceIdx).TrimEnd()
        $afterBrace = $trimmed.Substring($braceIdx + 1).TrimEnd()

        if ($afterBrace -match '^\s*$') {
            # Just func() {  → func()\n{
            $out.Add("${indent}${beforeBrace}")
            $out.Add("${indent}{")
            $changes++
            continue
        }
        if ($afterBrace -match '^\s*(.+)\}\s*$') {
            # func() { stmt; }  → func()\n{\n    stmt;\n}
            $stmtInside = $Matches[1].Trim()
            $out.Add("${indent}${beforeBrace}")
            $out.Add("${indent}{")
            $out.Add("${body}${stmtInside}")
            $out.Add("${indent}}")
            $changes++
            continue
        }
    }

    # ─── BRACELESS: control-flow keyword (...) followed by indented stmt ───
    # if (...)\n    stmt;  where next line is NOT { and is indented deeper
    if ($trimmed -match '^(if|while|for)\s*\(' -and $trimmed -notmatch '\{' -and $trimmed -notmatch ';\s*$') {
        # Look ahead for body
        $nextIdx = $i + 1
        while ($nextIdx -lt $lines.Count -and $lines[$nextIdx].Trim() -eq '') { $nextIdx++ }
        if ($nextIdx -lt $lines.Count) {
            $nextTrimmed = $lines[$nextIdx].Trim()
            $nextIndent = Get-Indent $lines[$nextIdx]
            if ($nextTrimmed -ne '{' -and $nextTrimmed -ne '' -and
                -not $nextTrimmed.StartsWith('//') -and
                $nextIndent.Length -gt $indent.Length) {
                # This is a braceless body — wrap it
                $out.Add($raw)
                $out.Add("${indent}{")
                $out.Add($lines[$nextIdx])
                $out.Add("${indent}}")
                $i = $nextIdx
                $changes++
                continue
            }
        }
    }

    # No pattern matched — emit as-is
    $out.Add($raw)
}

if ($DryRun) {
    Write-Host "Would make $changes changes to $Path"
} else {
    [System.IO.File]::WriteAllLines($Path, $out.ToArray())
    Write-Host "Fixed $changes patterns in $Path"
}
