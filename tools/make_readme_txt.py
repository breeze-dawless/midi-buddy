from bs4 import BeautifulSoup
import subprocess, re, sys
IN, OUT, LG = sys.argv[1], sys.argv[2], sys.argv[3]
s=BeautifulSoup(open(IN,encoding='utf-8').read(),'html.parser')
s.find('nav').decompose()
for t in s.find_all('table'):
    rows=t.find_all('tr'); head=[' '.join(c.get_text().split()) for c in rows[0].find_all(['th','td'])]
    ul=s.new_tag('ul')
    for r in rows[1:]:
        cells=r.find_all('td'); li=s.new_tag('li')
        first=s.new_tag('b'); first.string=' '.join(cells[0].get_text().split()); li.append(first)
        if len(cells)==2: li.append(': '+' '.join(cells[1].get_text().split()))
        else:
            for h,c in zip(head[1:],cells[1:]): li.append(s.new_tag('br')); li.append(f'{h}: '+' '.join(c.get_text().split()))
        ul.append(li)
    t.replace_with(ul)
for c in s.find_all('div',class_=['box','tip']):
    p=s.new_tag('p'); p.string=((('HINWEIS: ','TIPP: ') if LG=='de' else ('NOTE: ','TIP: '))[0 if 'box' in c['class'] else 1])+' '.join(c.get_text().split()); c.replace_with(p)
out=subprocess.run(['pandoc','-f','html','-t','plain','--columns=78'],input=str(s),capture_output=True,text=True).stdout
lines=out.split('\n'); res=[]
for i,l in enumerate(lines):
    res.append(l)
    if re.match(r'^\d{1,2}\. \S',l) and i+1<len(lines) and lines[i+1]=='' and len(l)<45:
        res.insert(-1,''); res.append('='*len(l))
out='\n'.join(res)
for h in [x.get_text(strip=True) for x in s.find_all('h3')]:
    out=out.replace('\n'+h+'\n\n','\n'+h+'\n'+'-'*len(h)+'\n\n',1)
out=out.replace('MIDI-Buddy\n','MIDI-BUDDY\n'+'='*10+'\n',1)
inh='\n'+('INHALT' if LG=='de' else 'CONTENTS')+'\n'+'\n'.join(f'  {x.get_text(strip=True)}' for x in s.find_all('h2'))+'\n'
out=re.sub(r'(128 [Pp]resets\.\n)', lambda m: m.group(1)+inh, out, count=1)
out=out.replace('( Controller-MIDI-Uebersetzer.html )','(Controller-MIDI-Uebersetzer.html)').replace('( LICENSE , LICENSES.chromium.html )','(LICENSE, LICENSES.chromium.html)')
out=re.sub(r'\n{3,}','\n\n',out).strip()+'\n'
out=re.sub(r'\(\s+([^()]+?)\s+\)', r'(\1)', out).replace(' , ',', ').replace(' ,',',')
open(OUT,'w',encoding='utf-8-sig',newline='\r\n').write(out)
