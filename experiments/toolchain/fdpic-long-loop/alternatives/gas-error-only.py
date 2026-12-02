import sys
p=sys.argv[1]; s=open(p).read()
a=s.index('  /* Widening loops for FDPIC (call0 ABI).')
b=s.index('  /* Widening loops with literals.  */')
s=s[:a]+s[b:]
open(p,'w').write(s)
