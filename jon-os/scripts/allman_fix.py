#!/usr/bin/env python3
"""allman_fix.py — Convert C files to Strict Allman brace style.

Usage:
    python allman_fix.py <file.c> [--dry-run]

Handles:
    FUNC-K&R:         void foo() {              → brace on next line
    K&R-BRACE:        if (cond) {               → brace on next line
    CUDDLED-ELSE:     } else {                  → three/four lines
    SINGLE-LINE-BRACED: if (cond) { body; }     → four lines
    SINGLE-LINE:      if (cond) body;           → four lines with braces
    BRACELESS:        if (cond)\n    body;       → add braces
"""
import re
import sys

# ── helpers ──────────────────────────────────────────────────────────

def get_indent(line):
    """Return leading whitespace."""
    return line[:len(line) - len(line.lstrip())]

def is_in_string_or_comment(line, pos):
    """Very rough check: is position inside a string literal or comment?"""
    in_str = False
    quote = None
    i = 0
    while i < pos:
        c = line[i]
        if in_str:
            if c == '\\':
                i += 2
                continue
            if c == quote:
                in_str = False
        else:
            if c == '"' or c == "'":
                in_str = True
                quote = c
            elif c == '/' and i + 1 < len(line):
                if line[i+1] == '/':
                    return True  # rest of line is comment
                if line[i+1] == '*':
                    return True  # block comment
        i += 1
    return in_str

CONTROL_KW = r'(?:if|else\s+if|while|for|switch|do)'
# Match control keyword with parenthesized condition (balanced parens)
CTRL_RE = re.compile(r'^(\s*)(' + CONTROL_KW + r')\s*(\(.*)')

def balance_parens(s):
    """Return index after the balanced closing paren, or -1."""
    depth = 0
    in_str = False
    quote = None
    i = 0
    while i < len(s):
        c = s[i]
        if in_str:
            if c == '\\':
                i += 2
                continue
            if c == quote:
                in_str = False
        else:
            if c == '"' or c == "'":
                in_str = True
                quote = c
            elif c == '(':
                depth += 1
            elif c == ')':
                depth -= 1
                if depth == 0:
                    return i + 1
        i += 1
    return -1

def is_func_sig(line):
    """Check if line looks like a function signature (not control flow)."""
    stripped = line.lstrip()
    # Must not start with a control keyword
    for kw in ['if ', 'if(', 'else ', 'while ', 'while(', 'for ', 'for(', 
                'switch ', 'switch(', 'do ', 'do{', 'return ', 'return;']:
        if stripped.startswith(kw):
            return False
    # Must contain balanced parens and end with ) {  or ) { ... }
    if '(' not in stripped:
        return False
    # Looks like: type name(...) {
    return True

# ── main passes ──────────────────────────────────────────────────────

def fix_cuddled_else(lines):
    """Split '} else {', '} else if (...) {', '} else' patterns."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)
        
        # Pattern: } else if (...) {
        m = re.match(r'^(\s*)\}\s*else\s+if\s*(\(.*)', line)
        if m:
            ind = m.group(1)
            rest = m.group(2)
            # Find balanced paren
            end = balance_parens(rest)
            if end > 0:
                cond = rest[:end]
                after = rest[end:].strip()
                result.append(ind + '}\n')
                if after == '{':
                    result.append(ind + 'else if ' + cond + '\n')
                    result.append(ind + '{\n')
                elif after.startswith('{') and after.endswith('}'):
                    # single-line braced: } else if (cond) { body; }
                    body = after[1:-1].strip()
                    result.append(ind + 'else if ' + cond + '\n')
                    result.append(ind + '{\n')
                    result.append(ind + '    ' + body + '\n')
                    result.append(ind + '}\n')
                elif after == '':
                    result.append(ind + 'else if ' + cond + '\n')
                else:
                    # body on same line, no braces: } else if (cond) body;
                    result.append(ind + 'else if ' + cond + '\n')
                    result.append(ind + '{\n')
                    result.append(ind + '    ' + after + '\n')
                    result.append(ind + '}\n')
                i += 1
                continue
            # Fallthrough if parens not balanced (shouldn't happen)

        # Pattern: } else {
        m = re.match(r'^(\s*)\}\s*else\s*\{(.*)$', line)
        if m:
            ind = m.group(1)
            after = m.group(2).strip()
            if after == '':
                result.append(ind + '}\n')
                result.append(ind + 'else\n')
                result.append(ind + '{\n')
            elif after.endswith('}'):
                # } else { body; }
                body = after[:-1].strip()
                result.append(ind + '}\n')
                result.append(ind + 'else\n')
                result.append(ind + '{\n')
                result.append(ind + '    ' + body + '\n')
                result.append(ind + '}\n')
            else:
                result.append(ind + '}\n')
                result.append(ind + 'else\n')
                result.append(ind + '{\n')
                result.append(ind + '    ' + after + '\n')
            i += 1
            continue

        # Pattern: } else (without brace)
        m = re.match(r'^(\s*)\}\s*else\s*$', line)
        if m:
            ind = m.group(1)
            result.append(ind + '}\n')
            result.append(ind + 'else\n')
            i += 1
            continue

        result.append(line)
        i += 1
    return result

def fix_kr_brace(lines):
    """Split 'if (cond) {' and 'func(...) {' patterns where { is on same line."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)
        
        # Skip lines that are just { or } or preprocessor
        if stripped.startswith('#') or stripped.startswith('/*') or stripped.startswith('*'):
            result.append(line)
            i += 1
            continue

        # Skip lines inside string literals or array inits or struct inits
        # Don't touch: static const struct { ... } or typedef struct ... {
        if 'typedef ' in stripped and 'struct' in stripped:
            result.append(line)
            i += 1
            continue
        if stripped.startswith('typedef '):
            result.append(line)
            i += 1
            continue

        # Check for line ending with ' {' (with possible trailing comment)
        # but not struct/union/enum definitions (those use non-Allman per style)
        rstripped = line.rstrip()
        
        if rstripped.endswith(' {') or rstripped.endswith('\t{') or rstripped.endswith('){'):
            # Split: everything before { on one line, { on next line
            brace_pos = rstripped.rfind('{')
            before = rstripped[:brace_pos].rstrip()
            
            # Skip if there's no content before { (it's already on its own line)
            if not before.strip():
                result.append(line)
                i += 1
                continue
            
            # Don't touch struct/union/enum typedefs (non-Allman per style guide)
            if re.match(r'^\s*(typedef\s+)?(struct|union|enum)\b', stripped):
                result.append(line)
                i += 1
                continue
            # Don't touch static const arrays/structs
            if 'struct' in stripped or 'union' in stripped or 'enum' in stripped:
                # Check if it's a type definition vs control flow
                if not re.match(r'^\s*' + CONTROL_KW, stripped):
                    result.append(line)
                    i += 1
                    continue
            
            # For multi-line function signatures, find the real indent
            # by tracking back to the line where the signature starts
            brace_indent = indent
            if before.strip().endswith(')') or before.strip().endswith(')'):
                # Look backwards through already-emitted lines to find sig start
                for j in range(len(result) - 1, max(len(result) - 10, -1), -1):
                    prev = result[j].rstrip()
                    if prev.endswith(','):
                        brace_indent = get_indent(result[j])
                        continue
                    else:
                        brace_indent = get_indent(result[j])
                        break
            
            result.append(indent + before.lstrip() + '\n')
            result.append(brace_indent + '{\n')
            i += 1
            continue

        result.append(line)
        i += 1
    return result

def fix_single_line_braced(lines):
    """Expand 'if (cond) { body; }' on one line to Allman."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)
        
        # Match: keyword (cond) { body; } or keyword (cond) { body; body2; }
        # Also match: do { ... } while (...);
        m = re.match(r'^(\s*)(' + CONTROL_KW + r')\s*(\(.*)$', line)
        if m:
            ind = m.group(1)
            kw = m.group(2)
            rest = m.group(3)
            end = balance_parens(rest)
            if end > 0:
                cond = rest[:end]
                after = rest[end:].strip()
                # Check for { body; } pattern
                if after.startswith('{') and after.endswith('}'):
                    body = after[1:-1].strip()
                    if body:  # non-empty body
                        result.append(ind + kw + ' ' + cond + '\n')
                        result.append(ind + '{\n')
                        # Split multiple statements
                        result.append(ind + '    ' + body + '\n')
                        result.append(ind + '}\n')
                        i += 1
                        continue

        # Non-keyword single-line-braced patterns (rare, but check)
        # e.g., while (sym) { ... free(sym); sym = nx; }
        m = re.match(r'^(\s*)(while)\s*(\(.*)', line)
        if m and '{' in line and line.rstrip().endswith('}'):
            ind = m.group(1)
            kw = m.group(2)
            rest = m.group(3)
            end = balance_parens(rest)
            if end > 0:
                cond = rest[:end]
                after = rest[end:].strip()
                if after.startswith('{') and after.endswith('}'):
                    body = after[1:-1].strip()
                    if body:
                        result.append(ind + kw + ' ' + cond + '\n')
                        result.append(ind + '{\n')
                        result.append(ind + '    ' + body + '\n')
                        result.append(ind + '}\n')
                        i += 1
                        continue

        result.append(line)
        i += 1
    return result

def fix_single_line(lines):
    """Expand 'if (cond) body;' (no braces) to Allman with braces."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)

        # Match control keyword with parens
        m = re.match(r'^(\s*)(if|else\s+if|while|for|switch)\s*(\(.*)', line)
        if m:
            ind = m.group(1)
            kw = m.group(2)
            rest = m.group(3)
            end = balance_parens(rest)
            if end > 0:
                cond = rest[:end]
                after = rest[end:].strip()
                # If there's code after the condition (not just { or empty)
                if after and after != '{' and not after.startswith('{'):
                    # Check for inline if/else: if (cond) body; else body2;
                    # Split on ' else ' but be careful about nested expressions
                    else_match = re.search(r';\s*else\s+', after)
                    if else_match:
                        if_body = after[:else_match.start() + 1].strip()
                        else_part = after[else_match.end():].strip()
                        result.append(ind + kw + ' ' + cond + '\n')
                        result.append(ind + '{\n')
                        result.append(ind + '    ' + if_body + '\n')
                        result.append(ind + '}\n')
                        # Check if else_part has its own if (else if ...)
                        if else_part.startswith('if ') or else_part.startswith('if('):
                            # else if — will be processed in next iteration
                            result.append(ind + 'else ' + else_part + '\n')
                        else:
                            result.append(ind + 'else\n')
                            result.append(ind + '{\n')
                            result.append(ind + '    ' + else_part + '\n')
                            result.append(ind + '}\n')
                        i += 1
                        continue
                    # Regular single-line body: if (cond) body;
                    result.append(ind + kw + ' ' + cond + '\n')
                    result.append(ind + '{\n')
                    result.append(ind + '    ' + after + '\n')
                    result.append(ind + '}\n')
                    i += 1
                    continue

        # 'else body;' on one line (no braces, no if)
        m = re.match(r'^(\s*)else\s+(?!if\b)(.+)$', line)
        if m:
            ind = m.group(1)
            body = m.group(2).strip()
            if body and body != '{' and not body.startswith('{'):
                result.append(ind + 'else\n')
                result.append(ind + '{\n')
                result.append(ind + '    ' + body + '\n')
                result.append(ind + '}\n')
                i += 1
                continue

        result.append(line)
        i += 1
    return result

def fix_braceless(lines):
    """Fix braceless multi-line: if (cond)\\n    body; → add braces."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)
        
        # Check for control keyword ending without { on next line
        # Match: if (cond) or while (cond) or for (...) at end of line, followed by
        # a non-brace line
        m = re.match(r'^(\s*)(if|else\s+if|while|for)\s*(\(.*)', line)
        if m:
            ind = m.group(1)
            kw = m.group(2)
            rest = m.group(3)
            end = balance_parens(rest)
            if end > 0:
                cond = rest[:end]
                after = rest[end:].strip()
                # Line ends with just the condition (no body, no brace)
                if after == '' and i + 1 < len(lines):
                    next_line = lines[i + 1]
                    next_stripped = next_line.lstrip()
                    # If next line is not { and not a comment/blank
                    if next_stripped and not next_stripped.startswith('{') and not next_stripped.startswith('//') and not next_stripped.startswith('/*'):
                        # This is braceless — add braces
                        result.append(ind + kw + ' ' + cond + '\n')
                        result.append(ind + '{\n')
                        result.append(ind + '    ' + next_stripped.rstrip() + '\n')
                        result.append(ind + '}\n')
                        i += 2
                        continue

        # else\n    body;
        m = re.match(r'^(\s*)else\s*$', line)
        if m and i + 1 < len(lines):
            ind = m.group(1)
            next_line = lines[i + 1]
            next_stripped = next_line.lstrip()
            if next_stripped and not next_stripped.startswith('{') and not next_stripped.startswith('//') and not next_stripped.startswith('/*'):
                result.append(ind + 'else\n')
                result.append(ind + '{\n')
                result.append(ind + '    ' + next_stripped.rstrip() + '\n')
                result.append(ind + '}\n')
                i += 2
                continue

        result.append(line)
        i += 1
    return result

def fix_func_kr(lines):
    """Split function definitions with brace on same line."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.lstrip()
        indent = get_indent(line)
        rstripped = line.rstrip()
        
        # Already handled by fix_kr_brace for control flow
        # This specifically handles function definitions
        # A function definition has: [qualifiers] type name(params) {
        # and does NOT start with a control keyword
        
        result.append(line)
        i += 1
    return result

def process_file(filepath, dry_run=False):
    with open(filepath, 'r', encoding='utf-8') as f:
        content = f.read()
    
    # Normalize to \n
    content = content.replace('\r\n', '\n').replace('\r', '\n')
    
    lines = content.split('\n')
    # Add newline to each for processing
    lines = [l + '\n' for l in lines]
    
    # Apply passes in order
    lines = fix_cuddled_else(lines)
    lines = fix_kr_brace(lines)
    lines = fix_single_line_braced(lines)
    lines = fix_single_line(lines)
    lines = fix_braceless(lines)
    
    result = ''.join(lines)
    # Ensure single trailing newline
    result = result.rstrip('\n') + '\n'
    
    if dry_run:
        import difflib
        orig_lines = content.splitlines(keepends=True)
        new_lines = result.splitlines(keepends=True)
        diff = list(difflib.unified_diff(orig_lines, new_lines, 
                                          fromfile=filepath, tofile=filepath + '.fixed'))
        if diff:
            changes = sum(1 for d in diff if d.startswith('+') and not d.startswith('+++'))
            print(f"Would make ~{changes} line changes in {filepath}")
            for d in diff[:300]:
                sys.stdout.write(d)
                if not d.endswith('\n'):
                    sys.stdout.write('\n')
            if len(diff) > 300:
                print(f"... ({len(diff) - 300} more diff lines)")
        else:
            print(f"No changes needed in {filepath}")
    else:
        with open(filepath, 'w', encoding='utf-8', newline='\n') as f:
            f.write(result)
        orig_count = content.count('\n')
        new_count = result.count('\n')
        print(f"Fixed {filepath}: {orig_count} -> {new_count} lines")

if __name__ == '__main__':
    if len(sys.argv) < 2:
        print("Usage: python allman_fix.py <file.c> [--dry-run]")
        sys.exit(1)
    
    filepath = sys.argv[1]
    dry_run = '--dry-run' in sys.argv
    process_file(filepath, dry_run)
