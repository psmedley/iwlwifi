# Static stack-depth estimate for the MAC32 build (a rough audit, not a proof).
# Disassemble the objects first:  for f in src/obj/*.obj; do wdis $f > dis/$(basename $f .obj).txt; done
# then set D below to that directory and run:  python3 tools/stackdepth.py _m32_defer _mac32_strategy
# Frame = return address + pushed registers + sub esp; +48 bytes per level are added for arguments (the 'through' helper uses 16).
# Indirect calls are not followed (the ones in this driver are leaf trace helpers).
import re,sys,glob,collections
D='/tmp/claude-0/s/341006660773/scratchpad/dis/'
fr={}; calls=collections.defaultdict(set); ind=collections.defaultdict(int); mod={}
for f in glob.glob(D+'*.txt'):
    cur=None; first=True; pushes=0; sub=0; inpro=False
    for line in open(f,errors='replace'):
        m=re.match(r'^[0-9A-Fa-f]{4}\s+([\w$@.?]+):\s*$',line)
        if m and m.group(1).startswith('L$'): continue
        if m:
            if cur: fr[cur]=4+4*pushes+sub
            cur=m.group(1); mod[cur]=f.split('/')[-1][:-4]; pushes=0; sub=0; inpro=True; continue
        if not cur: continue
        m=re.match(r'^[0-9A-Fa-f]{4}\s+(?:[0-9A-F]{2}\s)+\s*(\w+)\s*(.*)$',line.rstrip())
        if not m: continue
        op,arg=m.group(1),m.group(2).strip()
        if inpro:
            if op=='push': pushes+=1; continue
            if op=='mov' and 'ebp,esp' in arg: continue
            if op=='sub' and arg.startswith('esp,'):
                sub+=int(arg.split(',')[1],16); continue
            if op in('mov','lea','xor','and','or','cld','sub','add'): 
                inpro= op in('mov','lea') and False
            inpro=False
        if op=='call':
            if arg.startswith('dword ptr') or re.match(r'^e[a-z]{2}$',arg): ind[cur]+=1
            else: calls[cur].add(arg.split('+')[0])
    if cur: fr[cur]=4+4*pushes+sub
def depth(n,path,memo={}):
    if n in path: return 0,[n]
    if n in memo: return memo[n]
    best=(0,[]);
    for c in calls.get(n,()):
        if c in fr:
            d,p=depth(c,path|{n})
            if d>best[0]: best=(d,p)
    r=(fr.get(n,0)+48+best[0],[n]+best[1])   # +48: pushed arguments / spills per level
    if not path: memo[n]=r
    return r
if __name__=='__main__':
    print('biggest frames:')
    for n,v in sorted(fr.items(),key=lambda x:-x[1])[:25]: print('%6d %-28s %s'%(v,n,mod[n]))
    for r in sys.argv[1:]:
        d,p=depth(r,frozenset())
        print('\n%s depth ~%d bytes via %s'%(r,d,' > '.join('%s(%d)'%(x,fr.get(x,0)) for x in p)))

def bfs(root,target):
    prev={root:None}; q=[root]
    while q:
        n=q.pop(0)
        if n==target: break
        for c in calls.get(n,()):
            if c in fr and c not in prev: prev[c]=n; q.append(c)
    if target not in prev: return None
    p=[]; n=target
    while n: p.append(n); n=prev[n]
    return p[::-1]
def through(root,target,slack=16):
    p=bfs(root,target)
    if not p: return None
    below,_=depth(target,frozenset()); below-=48; 
    return sum(fr[x]+slack for x in p[:-1])+below+slack, p
