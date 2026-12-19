"""tracesum.py trace.csv FROM TO: the motion changes of each character in a BD_TRACE recording."""
import csv,collections,sys
R=[r for r in csv.DictReader(open(sys.argv[1])) if int(sys.argv[2])<=int(r['v'])<=int(sys.argv[3])]
by=collections.defaultdict(list)
for r in R: by[r['i']].append(r)
for i,rs in by.items():
    out=[];last=None
    for r in rs:
        k=(r['motion'],r['move'])
        if k!=last: out.append(f"{r['v']}:{r['motion']}/{r['move']}"+(f"~{float(r['transdur'])*60:.0f}" if float(r['transdur']) else '')+f"[{float(r['start'])*60:.0f}-{float(r['end'])*60:.0f}]"+(f"x{float(r['rate']):g}" if r['rate']!='1' else '')); last=k
    print('actor',i,len(rs),'rows',len(out),'changes\n ',' '.join(out[:90]))
print('dt',collections.Counter(r['dt'] for r in R if r['i']=='0').most_common(6))
