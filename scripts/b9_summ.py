import json,sys
rows=[]
for l in open(sys.argv[1]):
    try: rows.append(json.loads(l))
    except: pass
asr=[r for r in rows if r.get('kind') in ('assertion','gate')]
print('rows',len(rows),'assertions',len(asr))
for r in asr:
    print(('ok  ' if r.get('ok') else 'FAIL'), r.get('step'), '' if r.get('ok') else str(r.get('details'))[:300].replace('\n',' | '))
last=rows[-1] if rows else {}
if last.get('kind')=='summary': print('SUMMARY', {k:v for k,v in last.items() if k in('exit_status','failure','gate_failures','qualified','completed','attempted')} if False else {k:(v if not isinstance(v,list) else len(v)) for k,v in last.items() if k not in('blob_sha256',)})
