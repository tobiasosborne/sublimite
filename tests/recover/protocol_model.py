#!/usr/bin/env python3
"""Model of docs/decisions/recovery-core.md at caf51480. Protocol code is generators: one yield after each system
call or commit. The driver explores every choice (stateless DFS with a visited set), and at each yield kills or cuts
the power, runs Start (crashing again inside Start), and compares contents with the typed history."""
import sys, time, multiprocessing as mp
from collections import Counter, OrderedDict
TORN=('TORN',); G=(200,); F0=(100,101); GARB=(-1,)
sys.setrecursionlimit(10000)
# ---------------------------------------------------------------- disk
class W:
    def __init__(w,fs):
        w.fs=fs; w.node={}; w.vol={}; w.dur={}; w.pend=(); w.nx=1; w.lk={}
    def copy(w):
        c=W.__new__(W); c.fs=w.fs; c.node=dict(w.node); c.vol=dict(w.vol); c.dur=dict(w.dur); c.pend=w.pend; c.nx=w.nx; c.lk=dict(w.lk); return c
    def key(w):
        return (tuple(sorted(w.vol.items())),tuple(sorted(w.dur.items())),w.pend,tuple(sorted(w.node.items())),tuple(sorted(w.lk.items())))
    def op(w,d,*ch):
        for n,i in ch:
            if i is None: w.vol.pop(n,None)
            else: w.vol[n]=i
        w.pend+=((d,ch),)
    def commit(w,d):
        for x in w.pend:
            if x[0]==d:
                for n,i in x[1]:
                    if i is None: w.dur.pop(n,None)
                    else: w.dur[n]=i
        w.pend=tuple(x for x in w.pend if x[0]!=d)
    # node = (data, synced length or synced data, version)
    def creat(w,name,data=()):
        if name in w.vol: return None
        i=w.nx; w.nx+=1; w.node[i]=(data,0,0); w.op(name[0],(name,i)); return i
    def lock(w,i,who):
        if w.lk.get(i,who)!=who: return False
        w.lk[i]=who; return True
    def close(w,i,who):
        if w.lk.get(i)==who: del w.lk[i]
    def append(w,i,*r): d,s,v=w.node[i]; w.node[i]=(d+r,s,v)
    def setdata(w,i,r): d,s,v=w.node[i]; w.node[i]=(r,s,v)
    def sync(w,i,d):
        x,s,v=w.node[i]; w.node[i]=(x,len(x),v)
        if w.fs=='ext4': w.commit(d)          # fsync of a file commits earlier name changes of its directory
    def rename(w,a,b):
        if a not in w.vol: return False
        i=w.vol[a]; w.op(a[0],(a,None),(b,i)); return True
    def unlink(w,a):
        if a not in w.vol: return False
        w.op(a[0],(a,None)); return True
    def ufile(w,name,data):                   # a foreign program's finished, durable file
        i=w.nx; w.nx+=1; w.node[i]=(data,len(data),0); w.vol[name]=i; w.commit('U'); w.dur[name]=i
    def gc(w):
        live=set(w.vol.values())|set(w.dur.values())|{i for x in w.pend for _,i in x[1]}
        w.node={i:n for i,n in w.node.items() if i in live}
    def kill(w): c=w.copy(); c.lk={}; c.gc(); return c
    def power(w):
        def subs(l):
            if w.fs=='ext4': return [l[:n] for n in range(len(l)+1)]
            return [tuple(x for j,x in enumerate(l) if m>>j&1) for m in range(1<<len(l))]
        out={}
        for r in subs(tuple(x for x in w.pend if x[0]=='R')):
            for u in subs(tuple(x for x in w.pend if x[0]=='U')):
                names=dict(w.dur)
                for _,ch in r+u:
                    for n,i in ch:
                        if i is None: names.pop(n,None)
                        else: names[n]=i
                bases=[{}]
                for n,i in names.items():
                    d,s,v=w.node[i]
                    if n[0]=='R':
                        opt=[d[:k] for k in range(s,len(d)+1)]
                        if len(d)>s: opt.append(d[:s]+(TORN,))
                    else: opt=[d] if s==len(d) and d!=GARB else [d,GARB]
                    bases=[{**b,i:(o,len(o),v)} for b in bases for o in opt]
                for b in bases:
                    c=W(w.fs); c.vol=dict(names); c.dur=dict(names); c.node=b; c.nx=w.nx; out[c.key()]=c
        return out.values()
# ---------------------------------------------------------------- identities, runs
def content(t): return tuple(x for x,_ in t)
def ident(w,cls,p):
    i=w.vol.get('U/'+p)
    if i is None or not p: return None
    d,_,v=w.node[i]; return ('M',i,v) if cls=='M' else ('C',d)
def at(w,idn,p):
    i=w.vol.get('U/'+p)
    if not p or i is None or idn is None: return False
    d,_,v=w.node[i]; return d==idn[1] if idn[0]=='C' else (i,v)==idn[1:]
def fdata(w,p): i=w.vol.get('U/'+p); return None if i is None or not p else w.node[i][0]
def runs(toks,rng): return tuple(('R',s) if rng and s is not None else ('L',x) for x,s in toks)
def expand(rr,base):
    out=[]
    for k,v in rr:
        if k=='L': out.append((v,None))
        else:
            if base is None or v>=len(base): return None
            out.append((base[v],v))
    return tuple(out)
# ---------------------------------------------------------------- Start
class Out:
    def __init__(o): o.open=[]; o.lost=[]; o.deltmp=[]
def start(w,who,o,cfg,names=None):
    ls=sorted(n for n in w.vol if n[0]=='R')
    for n in ls:
        if not n.endswith('.tmp'): continue
        i=w.vol.get(n)
        if i is None: continue
        yield 'S tmp opened'
        if not w.lock(i,who): continue
        yield 'S tmp locked'
        if cfg['tmpcheck']:
            if w.vol.get(n)!=i: w.close(i,who); continue
            yield 'S tmp is at its name'
        j=w.vol.get(n)
        if j is not None: o.deltmp.append((j,w.lk.get(j)))
        w.unlink(n); yield 'S tmp unlinked'
        w.close(i,who)
    for n in ls:
        if n.endswith('.tmp') or n.endswith('.kept'): continue
        i=w.vol.get(n)
        if i is None: continue
        yield 'S id opened'
        if not w.lock(i,who): continue
        yield 'S id locked'
        if w.vol.get(n)!=i: w.close(i,who); continue
        yield 'S id is at its name'
        d=w.node[i][0]
        if TORN in d: d=d[:d.index(TORN)]
        if len(d)<2:                                # no whole TEXT: nothing was ever promised
            w.unlink(n); yield 'S empty id removed'; w.close(i,who); continue
        _,hp,base,cls=d[0]; text=None; p=hp; rest=None; saveds=[(k,r) for k,r in enumerate(d) if r[0]=='S']
        def play(t,frm,basec):
            for r in d[frm:]:
                if r[0]!='E': continue
                ins=expand(r[3],basec)
                if ins is None: return None
                t=t[:r[1]]+ins+t[r[1]+r[2]:]
            return t
        for k,r in reversed(saveds):
            if at(w,r[3],r[2]):
                p=r[2]; fc=fdata(w,p); bc=fdata(w,hp) if at(w,base,hp) else None
                text=play(tuple((x,j) for j,x in enumerate(fc)),r[1]+1,bc); rest=p; break
        else:
            bc=fdata(w,hp) if at(w,base,hp) else None
            t=expand(d[1][1],bc)
            if t is not None: text=play(t,2,bc)
            rest=hp if bc is not None else None
        away=cfg['wrongfile'] and p==hp and rest is None or cfg['wrongfile'] and rest==hp and not any(at(w,r[3],r[2]) for _,r in saveds)
        away=away and hp and [r[2] for _,r in saveds if r[2]!=hp]     # a Save As to another name: did it happen? unknown
        if text is None:
            w.rename(n,n+'.kept'); o.lost.append(n); yield 'S kept aside'; w.close(i,who); continue
        c=content(text); fc=fdata(w,p)
        if away: p=away[-1]; rest=None; fc=()
        if p and fc==c and not away:
            if cfg['startsync']:
                j=w.vol['U/'+p]; dd,_x,vv=w.node[j]; w.node[j]=(dd,len(dd),vv); w.commit('U'); yield 'S file and its directory synced'
            w.unlink(n); yield 'S equal, id removed'; w.close(i,who); continue
        ordinary = rest is not None or not p or fc is None
        if away: ordinary=False
        if cfg['onetext'] and ordinary and p and any(q==p for q,_,_,_ in o.open): ordinary=False
        if not ordinary: p=p+'.recovered'; rest=None
        nb=ident(w,cls,rest) if rest else None
        if rest and cfg['startsync']:
            j=w.vol['U/'+rest]; dd,_x,vv=w.node[j]; w.node[j]=(dd,len(dd),vv); w.commit('U'); yield 'S file and its directory synced'
        if rest is None: text=tuple((x,None) for x in c)
        o.open.append((p,c,'ordinary' if ordinary else 'recovered',n))
        t=w.creat(n+'.tmp')
        if t is None: continue
        yield 'S rebuild tmp made'
        if not w.lock(t,who): continue              # OFF: <id> stays, locked, no appends
        yield 'S rebuild tmp locked'
        w.append(t,('H',p,nb,cls),TORN); yield 'S rebuild half written'
        w.setdata(t,(('H',p,nb,cls),('X',runs(text,cls!='S' and rest is not None)))); yield 'S rebuild written'
        w.sync(t,'R'); yield 'S rebuild synced'
        if not w.rename(n+'.tmp',n): continue
        yield 'S rebuild renamed'
        if cfg['rdsync']: w.commit('R'); yield 'S recover/ synced'
        w.close(i,who)
# ---------------------------------------------------------------- the editor's side
class Prune(Exception): pass
class A:
    def __init__(s,w,cls,cfg,ch,edits,bars,fgn,fault,untitled=False):
        s.w=w; s.cls=cls; s.cfg=cfg; s.ch=ch; s.ed=edits; s.bars=bars; s.fgn=fgn; s.fault=fault; s.hit=False
        s.n='R/a'; s.who='A'
        if untitled: s.path=''; s.rest=None; s.restc=(); s.origc=(); s.text=()
        else:
            w.ufile('U/p',F0); s.path='p'; s.rest=ident(w,cls,'p'); s.restc=F0; s.origc=F0; s.text=tuple((x,j) for j,x in enumerate(F0))
        s.orig=s.rest; s.hist=(content(s.text),); s.state='NONE'; s.fd=None; s.base=None; s.snapped=False; s.nrec=0
        s.lok=s.lop=0; s.job=None; s.dest=None; s.tok=1; s.tail=(); s.closing=False; s.discarded=False; s.gone=False
        s.S=None; s.k=None; s.tid=None; s.sv=False; s.can=False; s.foreign=False; s.maybe=None; s.keep=False; s.risk=False; s.fold=False; s.nds=0; s.nodur=False; s.trace=[]
    def key(s): return (s.path,s.rest,s.text,s.hist,s.state,s.fd,s.base,s.snapped,s.nrec,s.lok,s.lop,s.job,s.dest,s.tail,s.closing,s.discarded,s.gone,s.S,s.k,s.tid,s.sv,s.can,s.foreign,s.maybe,s.hit,s.ed,s.bars,s.fgn,s.keep,s.risk,s.fold,s.nds,s.nodur)
    def last(s): return len(s.hist)-1
    def clean(s): return s.hist[-1]==s.restc and s.path!='' or (s.path=='' and s.hist[-1]==())
    def bad(s,site):
        if s.fault is None or s.fault[0]!=site: return False
        if s.hit: return s.fault[1]=='always'
        if s.ch(2,'fail '+site): s.hit=True; return True
        return False
    def rng(s): return s.cls!='S' and s.orig is not None and s.orig==s.base and not s.snapped
    # -- one edit
    def edit(s,kind):
        w=s.w; t=s.text
        if kind=='T': off,old,ins=len(t),0,((s.tok,None),); s.tok+=1
        elif s.origc:
            if t and t[0]==(s.origc[0],0): off,old,ins=0,1,()
            else: off,old,ins=0,0,((s.origc[0],0),)
        else:
            if not t: return
            off,old,ins=len(t)-1,1,()
        pre=t; s.text=t[:off]+ins+t[off+old:]; s.hist+=(content(s.text),); yield 'committed '+kind
        if s.clean() and s.job is None and not s.nodur:
            yield from s.drop(); s.lok=s.last(); return
        rec=lambda r:('E',off,old,runs(ins,r))
        if s.state=='CUR': yield from s.put(rec(s.rng()))
        elif s.state=='REB': s.tail+=(rec(s.cls!='S' and s.orig==s.rest and s.orig is not None and s.job=='rebuild'),)
        elif s.state=='NONE':
            if s.job is None or s.cfg['birth']!='defer': yield from s.birth(pre,rec)
            else: s.state='OFF'
    def drop(s,disc=False):
        if s.nodur and not disc: return                    # our rename is not durable yet: <id> stays
        had=s.fd is not None
        yield from s.drop1(disc)
        if had and s.cfg['rmsync']: s.w.commit('R'); yield 'recover/ synced'
    def drop1(s,disc=False):                       # remove <id>: unlink, then release the lock
        if s.fd is None and disc: s.discarded=True
        if s.fd is not None:
            if s.cfg['unlock_first']: s.w.close(s.fd,s.who); yield 'unlocked'
            s.state='NONE'; s.w.unlink(s.n); s.discarded=disc; yield 'id unlinked'; s.w.close(s.fd,s.who); s.fd=None
        s.state='NONE'
    def put(s,rec):
        if s.bad('recwrite'):
            s.w.append(s.fd,TORN); s.nrec+=1; s.state='OFF'; yield 'append torn'
            if s.job is None: yield from s.rebuild()
            return
        s.w.append(s.fd,rec); s.nrec+=1; s.lok=s.last(); yield 'appended'
    def birth(s,pre,rec):
        w=s.w; clean_text=runs(pre,s.cls!='S' and s.orig==s.rest) if s.orig==s.rest else tuple(('R',j) for j in range(len(pre)))
        if s.cls=='S' or s.rest is None: clean_text=tuple(('L',x) for x,_ in pre)
        s.state='OFF'
        if s.nodur and s.cls!='S': return
        i=w.creat(s.n+'.tmp')
        if i is None: return
        yield 'birth tmp made'
        if s.bad('lock') or not w.lock(i,s.who): return
        yield 'birth tmp locked'
        inside=s.job=='save'; s.base=s.rest; ok_r=s.cls!='S' and s.orig==s.rest and s.orig is not None
        if inside and s.cfg['birth']=='nowfix': ok_r=False
        elif not inside: pass
        if s.bad('recwrite'): w.append(i,TORN); yield 'birth torn'; w.unlink(s.n+'.tmp'); yield 'birth tmp unlinked'; w.close(i,s.who); return
        rs=[('H',s.path,s.rest,s.cls),('X',clean_text)]
        if inside and s.cfg['birth']=='nowfix' and s.tid is not None and s.k==1: rs.append(('S',1,s.dest,s.tid)); s.sv=True
        rs.append(rec(ok_r)); w.append(i,*rs); yield 'birth written'
        if not w.rename(s.n+'.tmp',s.n): w.close(i,s.who); yield 'birth rename refused'; return
        s.fd=i; s.nrec=len(rs); s.snapped=inside and s.cfg['birth']=='nowfix'; s.state='CUR'; s.lok=s.last(); yield 'born'
    def rebuild(s,literal=False):
        w=s.w
        if s.cls=='M' and not (s.orig==s.rest) or s.nodur: s.state='OFF'; return     # the literal cap
        s.state='OFF'
        i=w.creat(s.n+'.tmp')
        if i is None: return
        yield 'rebuild tmp made'
        if s.bad('lock') or not w.lock(i,s.who):
            if s.cfg['lockfail']=='unlink': w.unlink(s.n+'.tmp'); yield 'rebuild tmp unlinked'
            return
        s.job='rebuild'; s.state='REB'; s.tail=(); yield 'rebuild tmp locked'
        snap=s.text; h=('H',s.path,s.rest,s.cls); r=s.cls!='S' and s.orig==s.rest and s.orig is not None and not literal
        def giveup():
            s.state='OFF'; w.unlink(s.n+'.tmp'); yield 'rebuild tmp unlinked'; w.close(i,s.who); s.job=None
        w.append(i,h,TORN); yield 'rebuild half written'
        if s.bad('recwrite'): yield from giveup(); return
        w.setdata(i,(h,('X',runs(snap,r)))); yield 'rebuild written'
        yield from s.gap()
        if s.bad('recsync'): yield from giveup(); return
        w.sync(i,'R'); yield 'rebuild synced'
        yield from s.gap()
        if s.closing or (s.can and not s.cfg['savewaits'] and s.ch(2,'save ends rebuild')): yield from giveup(); return
        if s.tail:
            if s.bad('recwrite'): w.append(i,TORN); yield 'tail torn'; yield from giveup(); return
            w.append(i,*s.tail); yield 'tail appended'
        if s.bad('recrename') or not w.rename(s.n+'.tmp',s.n): yield from giveup(); return
        old,s.fd=s.fd,i; s.nrec=2+len(s.tail); s.tail=(); s.base=s.rest; s.snapped=False; s.state='CUR'; s.job=None; s.lok=s.last(); yield 'rebuilt'
        if old is not None: w.close(old,s.who)
        if s.clean(): yield from s.drop()
    def barrier(s):
        if s.state!='CUR' or s.fd is None: return
        if s.bad('recsync'):
            s.state='OFF'; yield 'sync failed'
            if s.job is None: yield from s.rebuild()
            return
        s.w.sync(s.fd,'R'); l=s.lok; yield 'id synced'
        if s.cfg['rdsync']: s.w.commit('R'); yield 'recover/ synced'
        s.lop=max(s.lop,l)
    def gap(s):
        opts=['-']
        if not s.closing:
            if s.ed: opts+=['T','X']
            if s.bars and s.state=='CUR': opts.append('sync')
            if s.fgn and s.path and s.job!='rebuild': opts.append('foreign')
        if len(opts)==1: return
        c=opts[s.ch(len(opts),opts)]
        if c in 'TX': s.ed-=1; yield from s.edit(c)
        elif c=='sync': s.bars-=1; yield from s.barrier()
        elif c=='foreign':
            s.fgn-=1; s.foreign=True; s.w.ufile('U/'+s.path,G); yield 'foreign replaced the file'
            if s.job is None and s.state=='CUR' and s.cls!='S': yield from s.rebuild()
    def save(s,dest,inplace=False):
        w=s.w
        if inplace and s.cls=='M': return
        if inplace:
            yield from s.rebuild(literal=True)
            if s.state!='CUR':
                if s.ch(2,'the user says stop'): return
                s.risk=True
        s.job='save'; s.S=s.last(); Sc=s.hist[-1]; s.k=s.nrec-1 if s.state=='CUR' else 1 if s.state=='NONE' else None
        if s.state=='REB': s.state='OFF'
        s.snapped=True; s.dest=dest; s.tid=None; s.sv=False; s.maybe=None; yield 'snapshot'
        yield from s.gap()
        ok=not s.bad('usr')
        if ok:
            t=None
            if not inplace: w.vol.pop('U/tmp',None); t=w.creat('U/tmp',Sc); yield 'temp written'; w.sync(t,'U'); yield 'temp synced'
            tid=('C',Sc); yield from s.gap()
            if s.state=='CUR':
                if s.bad('recwrite'): w.append(s.fd,TORN); s.nrec+=1; s.state='OFF'; yield 'SAVED torn'
                else: w.append(s.fd,('S',s.k,dest,tid)); s.nrec+=1; s.sv=True; yield 'SAVED appended'
            s.tid=tid
            yield from s.gap()
            if s.sv:
                l=s.lok if s.state=='CUR' else s.lop
                if s.bad('recsync'): s.state='OFF'; s.sv=False; yield 'SAVED not synced'
                else:
                    w.sync(s.fd,'R'); yield 'SAVED synced'
                    if s.cfg['rdsync']: w.commit('R'); yield 'recover/ synced'
                    s.lop=max(s.lop,l)
            yield from s.gap()
            ok=not s.bad('usr') and not (s.foreign and dest==s.path and not s.ch(2,'overwrite'))
        if not ok:
            if 'U/tmp' in w.vol: w.unlink('U/tmp'); yield 'temp unlinked'
            s.job=None; s.dest=None; s.tid=None
        else:
            if inplace:
                j=w.vol['U/'+dest]; w.node[j]=(GARB,0,1); yield 'in place, half'
                w.node[j]=(Sc,0,1)
            else: w.rename('U/tmp','U/'+dest)
            s.maybe=dest; s.lok=max(s.lok,s.S); s.fold=s.foreign; s.foreign=False; yield 'renamed'
            if s.cfg['rm_early'] and not s.sv and s.fd is not None: yield from s.drop(); s.state='OFF'
            yield from s.gap()
            synced=False
            for s.nds in range(2):
                if not s.bad('usrdirsync'):
                    if inplace: d,_x,v=w.node[w.vol['U/'+dest]]; w.node[w.vol['U/'+dest]]=(d,len(d),v)
                    w.commit('U'); synced=True; break
                yield 'directory sync failed'
            if synced: s.lop=max(s.lop,s.S); s.fold=False; s.nodur=False
            elif s.cfg['dirsync']=='keep': s.nodur=True
            s.path=dest; s.rest=tid; s.restc=Sc; s.maybe=None; s.job=None; s.dest=None; s.tid=None; s.risk=s.risk and not synced; yield 'saved'
            yield from s.gap()
            if s.clean():
                yield from s.drop(); s.lok=s.last()
            elif not s.sv and s.fd is not None and s.cfg['rm_unsaved'] and s.state!='CUR':
                if not s.nodur: s.lok=min(s.lok,s.S); s.lop=min(s.lop,s.S)
                yield from s.drop(); s.state='OFF'
        if not s.closing and not s.clean() and s.state!='CUR': yield from s.rebuild()
        elif s.clean() and s.fd is not None and not s.keep: yield from s.drop()
    def main(s,script):
        for j,op in enumerate(script):
            nxt=script[j+1] if j+1<len(script) else ''
            s.can=nxt.startswith('save')
            if op in ('T','X'): yield from s.edit(op)
            elif op=='gap': yield from s.gap()
            elif op=='rebuild':
                if s.state=='CUR': yield from s.rebuild()
            elif op=='timer':
                if s.state=='OFF' and not s.clean(): yield from s.rebuild()
            elif op=='deadtmp': i=s.w.creat(s.n+'.tmp'); s.w.lock(i,s.who); s.w.append(i,('H','p',s.rest,s.cls),TORN)
            elif op=='sync': yield from s.barrier()
            elif op.startswith('save'): yield from s.save(op[5:])
            elif op.startswith('inpl'): yield from s.save(op[5:],True)
            elif op=='closing': s.closing=bool(s.ch(2,'close now'))
            elif op=='discard':
                yield from s.drop(True); yield 'discarded'
                s.w.commit('R'); s.discarded='durable'; yield 'discard durable'
            elif op=='quit':
                for i in [i for i,o in s.w.lk.items() if o==s.who]: del s.w.lk[i]
                s.gone=True; yield 'quit'
            yield 'op done'
# ---------------------------------------------------------------- the oracle
def canon(w):                                # crash images: inode numbers in order of name, so equal images are equal
    m={}
    for n in sorted(w.vol): m.setdefault(w.vol[n],len(m)+1)
    for n in sorted(w.dur): m.setdefault(w.dur[n],len(m)+1)
    for _,ch in w.pend:
        for _n,i in ch:
            if i is not None: m.setdefault(i,len(m)+1)
    fix=lambda t:('M',m.get(t[1],0),t[2]) if t and t[0]=='M' else t
    c=W(w.fs); c.vol={n:m[i] for n,i in w.vol.items()}; c.dur={n:m[i] for n,i in w.dur.items()}; c.nx=len(m)+1
    for i,(d,s,v) in w.node.items():
        if i in m:
            if d and isinstance(d[0],tuple) and d[0][0]=='H': d=(('H',d[0][1],fix(d[0][2]),d[0][3]),)+d[1:]
            c.node[m[i]]=(d,s,v)
    c.pend=tuple((d,tuple((n,None if i is None else m[i]) for n,i in ch)) for d,ch in w.pend); return c
CACHE={}
def outcomes(w,cfg,depth,cnt):
    """Every end state of Start from this disk, Start itself being crashed at each of its steps (depth times)."""
    k=(w.key(),depth)
    if k in CACHE: return CACHE[k]
    res={}; o=Out(); c=w.copy(); cnt['distinct disks at Start']+=1; past=[]
    for lab in start(c,'S',o,cfg):
        cnt['start steps']+=1; past.append(lab)
        if depth:
            for m,im in [('KILL',c.kill())]+[('POWER',x) for x in c.power()]:
                for f,how in outcomes(canon(im),cfg,depth-1,cnt).items():
                    if m=='POWER': f=f[:2]+(True,)+f[3:]
                    if f not in res: res[f]=('Start: '+' > '.join(past),m)+how
    kept=tuple(n for n in c.vol if n.endswith('.kept'))
    f=(tuple(x[:3] for x in o.open),tuple(o.lost) or tuple(('' if cfg['tellfirst'] else 'never told: ')+n for n in kept),False,tuple(sorted((n[2:],c.node[i][0]) for n,i in c.vol.items() if n[0]=='U')))
    res[f]=(); CACHE[k]=res; return res
def judge(files,opened,lost,q):
    """q=(mode,hist,lo,paths,state,saved content of the path,discarded,foreign,cls)"""
    mode,hist,lo,paths,state,restc,disc,foreign,cls,_=q; good=hist[lo:]
    files=dict(files); fd=lambda p:files.get(p) if p else None
    if disc:
        if (disc=='durable' or mode=='kill') and (opened or lost): return 'RESURRECTED'
        return None
    if len(opened)>1: return 'TWICE'
    if opened:
        p,c,kind=opened[0]
        if c not in good:
            if (mode=='power' or state=='OFF') and c in hist and (any(fd(x) in good for x in paths) or foreign and any(x in good for x in restc)): return 'ghost: older text beside the safe file'
            return 'LOSS: older or wrong text'
        if kind=='ordinary':
            if p and p not in paths and not p.endswith('.recovered'):
                if any(fd(x) in good for x in paths) or foreign and any(x in good for x in restc): return 'ghost: older text beside the safe file'
                return 'WRONG FILE'
            if p and fd(p)==G: return 'NO NOTICE over a foreign version'
        elif not foreign and state!='OFF': return 'false notice (.recovered, nobody touched the file)'
        return None
    if any(p and fd(p) in good for p in paths) or (() in good and '' in paths and not lost) : return 'reported lost, but it is in the file' if lost else None
    if not lost and any(d in good for n,d in files.items() if n!='tmp'): return None
    if foreign and any(x in good for x in restc) and not lost: return None
    if lost and lost[0][:5]=='never': return 'kept aside, but NEVER TOLD'
    if lost: return None if foreign else 'REPORTED LOST'
    return 'LOSS: nothing came back'
def where(g):                                # the exact position in the protocol code
    out=[]
    while g is not None and hasattr(g,'gi_frame') and g.gi_frame is not None:
        out.append(g.gi_frame.f_lineno)
        if g.gi_code.co_name=='main': out.append(g.gi_frame.f_locals.get('j'))
        g=g.gi_yieldfrom
    return tuple(out)
class Run:
    def __init__(r,cfg,depth=1): r.cfg=cfg; r.seen=set(); r.vis=set(); r.bad=OrderedDict(); r.n=Counter(); r.depth=depth
    def report(r,kind,tr,q,extra):
        k=(kind,q[4],q[8],q[0])
        if k not in r.bad or len(r.bad[k][0])>len(tr): r.bad[k]=(list(tr),extra)
        r.n['BAD '+kind]+=1
    def recover(r,w,q,tr,depth):
        w=canon(w); k=(w.key(),q,depth)
        if k in r.seen: return
        r.seen.add(k); r.n['restarts judged']+=1
        for (opened,lost,pw,files),how in outcomes(w,r.cfg,depth,r.n).items():
            v=judge(files,opened,lost,q if not pw else ('power',q[1],q[9])+q[3:])
            if v: r.report(v,tr+list(how),q,(sorted((n,w.node[i][0]) for n,i in w.vol.items()),'opened',opened,'typed',q[1],'needed from',q[2]))
    def crash(r,a,tr):
        if a.risk: return
        w=a.w; paths=tuple({a.path}|({a.maybe} if a.maybe else set()))
        k=(w.key(),a.hist,a.lok,a.lop,paths,a.state,a.discarded,a.foreign or a.fold)
        if k in r.seen: return
        r.seen.add(k); r.n['crash states']+=1
        mk=lambda m,lo,f:(m,a.hist,lo,paths,a.state,(a.restc,)+((a.hist[a.S],) if a.maybe else ()),a.discarded,f,a.cls,a.lop)
        def go(c,m,lo):
            r.recover(c,mk(m,lo,a.foreign or a.fold),tr+[m.upper()],r.depth)
            for p in ([a.maybe] if a.maybe else [a.path]):
                if not p: continue
                for fo in ('replaced','deleted'):
                    d=c.copy()
                    if fo=='replaced': d.ufile('U/'+p,G)
                    else:
                        d.vol.pop('U/'+p,None); d.dur.pop('U/'+p,None)
                    r.recover(d,mk(m,lo,True),tr+[m.upper(),fo+' '+p],0)
        go(w.kill(),'kill',a.lok)
        for c in w.power(): go(c,'power',a.lop)
    def explore(r,make,script,limit=10**9):
        stack=[()]; 
        while stack:
            pre=stack.pop(); taken=[]
            def ch(n,what=''):
                j=len(taken); c=pre[j] if j<len(pre) else 0
                if j>=len(pre):
                    for x in range(n-1,0,-1): stack.append(tuple(taken)+(x,))
                taken.append(c); return c
            a=make(ch); tr=[]; mine=set(); r.n['lives']+=1; st=0
            g=a.main(script)
            for lab in g:
                st+=1; tr.append(lab)
                if len(taken)<len(pre): continue
                k=(where(g),lab,a.w.key(),a.key())
                if k in r.vis and k not in mine: break     # explored by an earlier life (not: a loop of this one)
                r.vis.add(k); mine.add(k); r.n['states']+=1
                r.crash(a,tr)
                if a.state=='CUR' and a.w.vol.get(a.n)!=a.fd: r.report('APPENDS TO UNLINKED',tr,(0,a.hist,0,0,a.state,0,0,0,a.cls),'')
            if r.n['lives']>limit: r.n['CUT']+=1; break

FIX=dict(wrongfile=True,startsync=True,dirsync='keep',rmsync=True,tellfirst=True,tmpcheck=True,onetext=True,rdsync=True,savewaits=True)
PAGE=dict(tmpcheck=False,wrongfile=False,savewaits=False,tellfirst=False,startsync=False,rmsync=False,onetext=False,rdsync=False,unlock_first=False,lockfail='leave',birth='defer',dirsync='remove',rm_unsaved=True,rm_early=False)
SITES=['recwrite','recsync','recrename','lock','usr','usrdirsync']
def job(a):
    name,script,cls,cfg,fs,ed,bars,fg,fault,unt,depth=a
    r=Run(cfg,depth); t=time.time()
    r.explore(lambda ch:A(W(fs),cls,cfg,ch,ed,bars,fg,fault,unt),script)
    return a,r.n,r.bad,time.time()-t
def scenarios(cfg,fs,big=True):
    L=[]
    faults=[None]+([] if cfg.get('nofault') else [(x,m) for x in SITES for m in ('once','always')])
    for cls in 'SCM':
        for f in faults:
            L.append(('one save',['T','sync','save:p','gap','discard'],cls,cfg,fs,2,1,0,f,False,1))
            L.append(('clean save as',['save:q','gap','T'],cls,cfg,fs,2,0,0,f,False,1))
            L.append(('clean save',['save:p','gap','T'],cls,cfg,fs,2,0,0,f,False,1))
            L.append(('save as',['X','sync','save:q','gap'],cls,cfg,fs,2,0,0,f,False,1))
            L.append(('rebuild',['T','sync','rebuild','gap','timer','gap','closing','discard'],cls,cfg,fs,2,1,0,f,False,1))
            L.append(('rebuild then save',['X','sync','rebuild','save:p','gap','timer'],cls,cfg,fs,1,0,0,f,False,1))
            L.append(('two saves',['T','save:p','X','save:p','gap'],cls,cfg,fs,2,0,0,f,False,0))
        L.append(('foreign',['T','sync','gap','save:p','gap','timer'],cls,cfg,fs,2,0,1,None,False,1))
        if cls!='M':
            for f in faults: L.append(('in place',['T','sync','inpl:p','gap'],cls,cfg,fs,1,0,0,f,False,1))
    for f in faults: L.append(('untitled',['T','sync','save:q','gap','save:q'],'S',cfg,fs,2,0,0,f,True,1))
    if fs=='posix': L=[x if x[8] is None else x[:10]+(0,) for x in L]
    return L
def short(tr): return ' > '.join(x for x in tr if x!='op done').replace('birth tmp made > birth tmp locked > birth written > born','BORN').replace('rebuild tmp made > rebuild tmp locked > rebuild half written > rebuild written','REBUILD..written').replace('temp written > temp synced','TEMP').replace('S id opened > S id locked > S id is at its name','S has id')
def show(res,maxn=60):
    tot=Counter(); best={}
    for a,n,bad,t in res:
        tot.update(n)
        for k,(tr,ex) in bad.items():
            k=tuple(map(str,k))
            if k not in best or len(best[k][1])>len(tr): best[k]=(a,tr,ex)
    print({k:v for k,v in tot.items() if k[:3]!='BAD'})
    tab={}; via={}
    for a,n,bad,t in res:
        for k in bad: via.setdefault(k[:2],set()).add('none' if a[8] is None else a[8][0])
    for (k,st,cls,m) in best: tab.setdefault((k,st),set()).add(cls+('!' if m=='power' else ''))
    for (k,st),v in sorted(tab.items()): print('  %-55s state %-4s %-18s fault: %s'%(k[:55],st,' '.join(sorted(v)),' '.join(sorted(via[k,st]))))
    for k,(a,tr,ex) in sorted(best.items(),key=str)[:maxn]:
        print('\n##',k,'|',a[0],a[2],a[4],'fault',a[8]); print('   ',short(tr)); print('   ',ex)
# ---------------------------------------------------------------- two editors: A's steps against Start in B (and in C)
def pair(a):
    name,cls,cfg,switches,pre=a
    n=Counter(); bad={}; stack=[()]
    while stack:
        pc=stack.pop(); taken=[]
        def ch(k,what=''):
            j=len(taken); c=pc[j] if j<len(pc) else 0
            if j>=len(pc):
                for x in range(k-1,0,-1): stack.append(tuple(taken)+(x,))
            taken.append(c); return c
        w=W('ext4'); n['interleavings']+=1; tr=[]; x=A(w,cls,cfg,lambda k,what='':0,0,0,0,None); oB,oC=Out(),Out()
        for _ in x.main(pre): pass
        dead='dead' in name
        if dead:
            for i in [i for i,o in w.lk.items() if o=='A']: del w.lk[i]
            x.gone=True
        P={'B':start(w,'B',oB,cfg)}
        if dead: P['C']=start(w,'C',oC,cfg)
        else: P['A']=x.main({'birth':['T'],'rebuild':['rebuild'],'rebuild twice, quit':['rebuild','rebuild','quit'],'save':['save:p'],'save typed':['Tsave'],'discard':['discard'],'quit':['quit'],'discard reopen':['discard','again']}[name])
        order=sorted(P); cur=order[ch(len(order),'first')]; left=switches; live=set(P)
        def flag(v): 
            if v not in bad or len(bad[v])>len(tr): bad[v]=list(tr)
        while live:
            if cur not in live: cur=sorted(live)[0]
            elif left and len(live)>1 and ch(2,'switch'): left-=1; cur=[q for q in sorted(live) if q!=cur][0]
            od=(oB if cur=='B' else oC).deltmp; nd=len(od)
            try: lab=next(P[cur]); tr.append(cur+': '+lab)
            except StopIteration: live.discard(cur); continue
            n['steps']+=1
            for i,o in od[nd:] if cur!='A' else []:
                if o not in (None,cur): flag('a live .tmp deleted')
                elif o is None: flag('a live .tmp deleted, just made, not yet locked')
            a_open=not x.gone and not x.discarded
            if (oB.open or oC.open) and a_open and not dead: flag('the text is open in A and in B')
            if oB.open and oC.open: flag('the text is open in B and in C')
            if x.discarded and (oB.open or oC.open): flag('a discarded text is open in B')
            if x.state=='CUR' and a_open and w.vol.get(x.n)!=x.fd: flag('A appends to an unlinked file')
        if x.state not in('CUR','NONE') and a_open and not dead: n['A ends OFF: '+name]+=1
        # afterwards everybody is killed: the text must still be there, or on the screen of one editor's rebuilt file
        o=Out(); c=w.kill()
        for _ in start(c,'D',o,cfg): pass
        txt=[t[1] for t in o.open]; want=x.hist[-1]
        if not x.discarded and not (x.state=='OFF' and a_open):
            if txt!=[want] and fdata(c,'p')!=want: flag('LOSS after both are killed')
        if x.discarded and txt: flag('RESURRECTED')
    return name,cls,n,bad
def pairs(cfg):
    L=[]
    for cls in 'SM':
        for nm,pre in (('birth',[]),('rebuild',['T']),('rebuild twice, quit',['T']),('save',['T']),('discard',['T']),('quit',['T']),('two starts, dead text',['T']),('two starts, dead rebuild',['T','deadtmp'])):
            L.append((nm,cls,cfg,2 if 'twice' in nm else 3,pre))
    return L
if __name__=='__main__' and sys.argv[1]=='pairs':
    ov=dict(x.split('=') for x in sys.argv[2:]); cfg=dict(PAGE)
    if 'fix=1' in sys.argv: cfg.update(FIX)
    for k,v in ov.items(): cfg[k]={'1':True,'0':False}.get(v,v)
    t=time.time(); tot=Counter(); best={}
    with mp.Pool() as p:
        for nm,cls,n,bad in p.imap_unordered(pair,pairs(cfg),chunksize=1):
            tot.update(n)
            for k,tr in bad.items():
                if k not in best or len(best[k][2])>len(tr): best[k]=(nm,cls,tr)
    print(dict(tot))
    for k,(nm,cls,tr) in best.items(): print('\n##',k,'|',nm,cls); print('   ',' > '.join(tr))
    print('time %.0fs'%(time.time()-t)); sys.exit()
if __name__=='__main__':
    ov=dict(x.split('=') for x in sys.argv[2:]); cfg=dict(PAGE)
    if 'fix=1' in sys.argv: cfg.update(FIX)
    for k,v in ov.items(): cfg[k]={'1':True,'0':False}.get(v,v)
    t=time.time(); L=scenarios(cfg,sys.argv[1])
    with mp.Pool() as p: res=p.map(job,sorted(L,key=lambda a:-(('one save','two saves','foreign','save as').index(a[0])<4 if a[0] in ('one save','two saves','foreign','save as') else 0)),chunksize=1)
    show(res); print('time %.0fs, slowest'%(time.time()-t),sorted(((round(t),a[0],a[2],str(a[8])) for a,_,_,t in res),reverse=True)[:5])
