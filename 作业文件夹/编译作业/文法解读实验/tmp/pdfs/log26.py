exec(open("tmp/pdfs/build26.py",encoding="utf-8-sig").read().split('s="""')[0])
for k,a in enumerate(logs[2:],3):
 if a.suffix=='.zip':
  z=zipfile.ZipFile(a);txt=z.read(next(x for x in z.namelist() if x.endswith('.md'))).decode('utf8')
 else:txt=a.read_text(encoding='utf8')
 (d/f'{k}.md').write_text(txt,encoding='utf8')
 print(k)
 msgs=re.split('(?m)^## ',txt)[1:]
 us=[(i+1,re.sub(r'\s+',' ',m.split('\n',1)[1].strip().split('My request:')[-1].strip())[:39]) for i,m in enumerate(msgs) if '用户' in m.splitlines()[0]]
 print(len(us),us[:7],us[-7:])
