import sys, re
# objdump -d on stdin: print loops, relaxed (wsr.lend), longest kept loop body in bytes
loops = relaxed = 0; longest = 0
for line in sys.stdin:
    m = re.match(r'\s*([0-9a-f]+):\s+[0-9a-f]+\s+(loop|loopgtz|loopnez)\s+a\d+,\s*([0-9a-f]+)', line)
    if m:
        loops += 1
        longest = max(longest, int(m.group(3), 16) - int(m.group(1), 16) - 3)
    elif 'wsr.lend' in line:
        relaxed += 1
print(loops, relaxed, longest)
