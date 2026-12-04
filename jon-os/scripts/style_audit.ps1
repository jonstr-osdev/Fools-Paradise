param([string]$OutFile = ".\build\style_audit_raw.txt")

$base = Split-Path $PSScriptRoot -Parent
$files = Get-ChildItem -Path "$base\kernel" -Recurse -Include *.c,*.h | Sort-Object FullName
$output = [System.Collections.ArrayList]::new()

# Helper: find index of outer closing ')' from a given start position.
# Returns -1 if unmatched (condition wraps to next line).
function Find-OuterParenEnd([string]$s, [int]$startIdx) {
    $depth = 0
    for ($j = $startIdx; $j -lt $s.Length; $j++) {
        if ($s[$j] -eq '(') { $depth++ }
        elseif ($s[$j] -eq ')') { $depth--; if ($depth -eq 0) { return $j } }
    }
    return -1
}

foreach ($file in $files) {
    $relPath = $file.FullName.Replace("$base\", "").Replace("\", "/")
    $lines = [System.IO.File]::ReadAllLines($file.FullName)
    $fileViolations = [System.Collections.ArrayList]::new()

    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        $lineNum = $i + 1
        $trimmed = $line.TrimStart()

        # Skip blank lines
        if ($trimmed.Length -eq 0) { continue }

        # Skip pure comment lines (rough filter)
        if ($trimmed.StartsWith("//") -or $trimmed.StartsWith("/*") -or $trimmed.StartsWith("*")) { continue }
        # Skip preprocessor
        if ($trimmed.StartsWith("#")) { continue }

        # ---- K&R BRACE: control keyword + { on same line ----
        # Uses balanced-paren matching to find the true end of condition
        if ($trimmed -match '^(if|while|for|switch)\s*\(') {
            $parenStart = $trimmed.IndexOf('(')
            $parenEnd = Find-OuterParenEnd $trimmed $parenStart
            if ($parenEnd -ge 0) {
                $after = $trimmed.Substring($parenEnd + 1)
                if ($after -match '^\s*\{') {
                    [void]$fileViolations.Add("L$lineNum|K&R-BRACE|$($line.TrimEnd())")
                }
            }
        }
        elseif ($trimmed -match '^do\s*\{') {
            [void]$fileViolations.Add("L$lineNum|K&R-BRACE|$($line.TrimEnd())")
        }
        elseif ($trimmed -match '^else\s*\{') {
            [void]$fileViolations.Add("L$lineNum|K&R-BRACE|$($line.TrimEnd())")
        }
        elseif ($trimmed -match '^else\s+if\s*\(') {
            $parenStart = $trimmed.IndexOf('(')
            $parenEnd = Find-OuterParenEnd $trimmed $parenStart
            if ($parenEnd -ge 0) {
                $after = $trimmed.Substring($parenEnd + 1)
                if ($after -match '^\s*\{') {
                    [void]$fileViolations.Add("L$lineNum|K&R-BRACE|$($line.TrimEnd())")
                }
            }
        }

        # ---- CUDDLED ELSE: } else  or  } else if ----
        if ($trimmed -match '^\}\s*else') {
            [void]$fileViolations.Add("L$lineNum|CUDDLED-ELSE|$($line.TrimEnd())")
        }

        # ---- SINGLE-LINE: body on same line as keyword ----
        # if (x) return;   if (x) foo();   while (x) bar();
        # Uses balanced-paren matching to avoid false positives from nested parens
        # e.g. if (func(a, b) < 0) is NOT a single-line violation
        if ($trimmed -match '^(if|while|for)\s*\(') {
            $parenStart = $trimmed.IndexOf('(')
            $parenEnd = Find-OuterParenEnd $trimmed $parenStart
            if ($parenEnd -ge 0) {
                $after = $trimmed.Substring($parenEnd + 1)
                if ($after -match '^\s+(?!\{)\S') {
                    [void]$fileViolations.Add("L$lineNum|SINGLE-LINE|$($line.TrimEnd())")
                }
            }
        }
        if ($trimmed -match '^else\s+(?!if)(?!\{)\S') {
            [void]$fileViolations.Add("L$lineNum|SINGLE-LINE|$($line.TrimEnd())")
        }

        # ---- SINGLE-LINE-BRACED: entire block on one line ----
        # if (x) { foo(); }   while (x) { bar(); }
        # Uses balanced-paren matching for keyword conditions
        if ($trimmed -match '^(if|else\s*if|while|for|switch)\s*\(') {
            $parenStart = $trimmed.IndexOf('(')
            $parenEnd = Find-OuterParenEnd $trimmed $parenStart
            if ($parenEnd -ge 0) {
                $after = $trimmed.Substring($parenEnd + 1)
                if ($after -match '^\s*\{.+\}') {
                    [void]$fileViolations.Add("L$lineNum|SINGLE-LINE-BRACED|$($line.TrimEnd())")
                }
            }
        }
        elseif ($trimmed -match '^else\b.*\{.+\}') {
            [void]$fileViolations.Add("L$lineNum|SINGLE-LINE-BRACED|$($line.TrimEnd())")
        }

        # ---- BRACELESS: keyword + condition, next line has no brace ----
        # Uses balanced-paren matching: only triggers when outer ')' ends the line
        $isBraceless = $false
        if ($trimmed -match '^(if|while|for)\s*\(') {
            $parenStart = $trimmed.IndexOf('(')
            $parenEnd = Find-OuterParenEnd $trimmed $parenStart
            if ($parenEnd -ge 0) {
                $after = $trimmed.Substring($parenEnd + 1).Trim()
                if ($after.Length -eq 0) { $isBraceless = $true }
            }
        }
        elseif ($trimmed -eq 'else') { $isBraceless = $true }

        if ($isBraceless) {
            $nextIdx = $i + 1
            while ($nextIdx -lt $lines.Count -and $lines[$nextIdx].Trim() -eq "") { $nextIdx++ }
            if ($nextIdx -lt $lines.Count) {
                $nextTrimmed = $lines[$nextIdx].TrimStart()
                if ($nextTrimmed.Length -gt 0 -and -not $nextTrimmed.StartsWith("{")) {
                    [void]$fileViolations.Add("L$lineNum|BRACELESS|$($line.TrimEnd())")
                }
            }
        }

        # ---- FUNC K&R: function definition with { on same line ----
        if ($trimmed -match '^\w[\w\s\*]*\w+\s*\([^;]*\)\s*\{' -and
            $trimmed -notmatch '^(if|else|while|for|switch|do|return|case|struct|union|enum|typedef)\b') {
            [void]$fileViolations.Add("L$lineNum|FUNC-K&R|$($line.TrimEnd())")
        }
    }

    if ($fileViolations.Count -gt 0) {
        [void]$output.Add("=== $relPath === ($($fileViolations.Count) violations)")
        foreach ($v in $fileViolations) {
            [void]$output.Add("  $v")
        }
        [void]$output.Add("")
    } else {
        [void]$output.Add("=== $relPath === CLEAN")
        [void]$output.Add("")
    }
}

$output.Add("--- TOTAL FILES: $($files.Count) ---") | Out-Null
$output | Out-File -FilePath $OutFile -Encoding utf8
Write-Host "Audit written to $OutFile ($($output.Count) lines)"
