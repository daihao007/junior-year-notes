from pathlib import Path
import html,re,json,zipfile
from playwright.sync_api import sync_playwright
d=Path('tmp/pdfs/design26')
out=Path('output/pdf')
out.mkdir(parents=True,exist_ok=True)
p=out/'编译器设计文档_填写与导出.html'
titles='参考编译器介绍 编译器总体设计 词法分析设计 语法分析设计 语义分析设计 代码生成设计 代码优化设计'.split()
tips=['可选阅读对象 chibicc。沿 main.c 的 cc1 追踪 tokenize_file、preprocess、parse、codegen。各阶段接收和返回什么？chibicc.h 把哪些结构暴露给后续阶段？请填写自己实际阅读的版本与出处。','从 parser.c 的 main 画出调用顺序。哪一步会阻止后端执行？语法树借用了谁的内存？对照参考编译器，哪些接口需要重新设计？','对照 int、intx、!= 和跨行注释。如何保存原文、判断双字符运算符并更新行号？从独立 lexer.c 到交付包的入口有什么变化？','用 a[i]=1; 和 a[i]+1; 跟踪 parseStmt。试探失败后要恢复什么？2+3*4 的优先级和 a-b-c 的结合性分别由哪段逻辑决定？','用内外层同名变量追踪作用域。离开内层后如何恢复查找？树上的 symbolId 怎样帮助后端？找一个非法实参并记录错误行。','从一个函数调用追到四元式和栈帧。条件右侧有输出时，哪个跳转能绕过它？比较生成前后临时量、标签与寄存器的对应关系。','分开检查四元式改写和后端寄存器分配。哪些指令即使结果未使用也不能删？选一段优化前后的输出解释差异，区分文件行数与执行周期。']
refs=['','parser:main parseCompUnit analyzeSemantics generateIr optimizeIr writeMips freeParserTrees','parser:getWordType fgetc addToken','parser:parseStmt rollbackParser parseAddExp parseMulExp','symbol:enterScope leaveScope addSymbol|semantic:analyzeNode analyzeSemantics','ir_gen:generateIr generateCondition generateCall|mips:beginFunction writeMips','optimize:optimizeIr propagate inlineLeaves|mips:allocateRegisters compareBranch']
logs=[None,None]+[next(Path('词法分析').rglob(k+'分析_AI*/对话记录.md')) for k in ['词法','语法','语义']]+[next(Path().glob('*AI*.zip')),next(Path('代码优化实验/交付').glob('*AI*.zip'))]
s="""<!doctype html><meta charset=utf-8><title>SysY 编译器设计文档</title><style>
*{box-sizing:border-box}body{background:#eef3f5;color:#173147;font:16px/1.75 'Microsoft YaHei',sans-serif;margin:auto;max-width:960px;padding:24px}header{position:sticky;top:0;background:#15344a;color:white;padding:14px;z-index:1}button{font:inherit;padding:4px 12px;border:0;border-radius:5px;background:#d8f3ec;cursor:pointer;margin-right:10px}section{background:white;padding:22px 32px;margin:24px 0;border-radius:10px}aside{background:#edf7f5;padding:16px;border-left:3px solid #168675;font-size:14px}h2{margin:4px 0 12px}h3{font-size:16px;color:#12675e;margin-bottom:6px}summary{cursor:pointer}pre{white-space:pre-wrap;overflow-wrap:anywhere;background:white;padding:10px}textarea,input{width:100%;font:inherit;border:1px solid #bdcdd4;padding:10px;border-radius:5px}textarea{min-height:110px;resize:vertical}article{display:none;white-space:pre-wrap;overflow-wrap:anywhere}a{color:#12675e}small{display:block} @page{size:A4;margin:21mm}
@media print{body{background:white;padding:0;font:12pt/1.75 SimSun}header,aside,textarea,input,nav{display:none}article{display:block}section{margin:0;padding:0}h2,h3{break-after:avoid}h2{font-size:16pt;margin-top:18pt}h3{font-size:13pt}h1{text-align:center;font-size:21pt}body.guide aside{display:block}body.guide article,body.guide h3{display:none}body.guide section{break-inside:avoid}body.guide{font:11pt/1.5 sans-serif}body.guide aside{font-size:10pt}body.guide details{display:none}}
</style><header><button onclick="save()">下载填写副本</button><button onclick="publish()">打印 / 另存 PDF</button><span id=statusText></span></header>
<h1>SysY 编译器设计文档</h1><nav>请独立撰写。绿色区域只供核对，打印时自动隐藏。每阶段按真实经历填写，区分模型建议、实际采纳和亲手修改。没有原始记录时注明回顾性整理。填写后下载副本保留进度。<br>源码行号对应「代码优化实验 / 交付 / 竞速排序_编译器源码.zip」。</nav>
<input value="戴昊　24373468"><article></article>"""
for i,t in enumerate(titles):
 s+=f'<section><h2>{i+1}　{t}</h2><aside>{tips[i]}'
 if not i:s+='<br><a href="https://github.com/rui314/chibicc/blob/main/main.c">main.c</a>　<a href="https://github.com/rui314/chibicc/blob/main/chibicc.h">chibicc.h</a>　<a href="https://github.com/rui314/chibicc">仓库与说明</a>'
 for group in filter(bool,refs[i].split('|')):
  f,names=group.split(':')
  lines=(d/(f+'.c')).read_text(encoding='utf8').splitlines()
  for name in names.split():
   hits=[j for j,l in enumerate(lines) if re.search(r'\b'+name+r'\s*\(',l) and not l.strip().startswith('//')]
   j=next((j for j in hits if not lines[j].startswith(' ') and ';' not in lines[j]),hits[0])
   s+=f'<details><summary>{f}.c　L{j+1}　{name}</summary><pre>'+html.escape('\n'.join(lines[j:j+14]))+'</pre></details>'
  s+=f'<small>{f}.c　'+ ' · '.join(re.findall(f+'.c　L(\\d+　\\w+)',s.split('<aside>')[-1]))+'</small>'
 if i>=2:
  a=logs[i]
  if a.suffix=='.zip':
   z=zipfile.ZipFile(a);a2=next(x for x in z.namelist() if x.endswith('.md'));txt=z.read(a2).decode('utf8')
  else:txt=a.read_text(encoding='utf8')
  nums=[str(j+1) for j,l in enumerate(txt.splitlines()) if l.startswith('## ') and '用户' in l]
  s+=f'<small>交互记录　{a}　|　用户消息起始行 {", ".join(nums[:6])}</small>'
 if i==5:s+='<small>交付包本地复测　'+html.escape((d/'testfile.txt').read_text())+'<br>两种模式均输出 14，无 X。ir.txt 从 29 行变为 16 行，mips.txt 从 81 行变为 28 行。</small>'
 if i==6:s+='<small>交付目录 FinalCycles.csv 第 15 行　A14 记录为 496 → 109 周期，降幅 78.0242%。这是历史数据，配套文件为 testfile14 压缩包。</small>'
 s+='</aside>'
 fields=['阅读对象与来源','总体结构与文件组织','接口设计与数据传递'] if i==0 else ['总体结构与文件组织','接口设计与执行顺序','实现后的调整'] if i==1 else ['编码前的设计','编码完成后的修改','模型生成代码评价与人工修改']
 for field in fields:s+=f'<h3>{field}</h3><textarea></textarea><article></article>'
 s+='</section>'
s+="""<script>
const items=[...document.querySelectorAll('textarea,input')];
function refresh(){let n=0;for(let x of items){x.nextElementSibling.textContent=x.value;if(x.value.trim())n++}statusText.textContent='已填 '+n+' / '+items.length}
function save(){refresh();let copy=document.documentElement.cloneNode(true);copy.querySelectorAll('textarea,input').forEach((x,i)=>{if(i)x.textContent=items[i].value;else x.setAttribute('value',items[i].value)});let a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['<!doctype html>'+copy.outerHTML],{type:'text/html;charset=utf-8'}));a.download='SysY设计文档_个人副本.html';a.click()}
function publish(){refresh();let x=items.find(x=>!x.value.trim());if(x){x.focus();alert('还有空白项，请按实际情况填写。');return}print()}
onbeforeprint=refresh;oninput=refresh;refresh()
</script>"""
p.write_text(s,encoding='utf8')
import fitz
with sync_playwright() as w:
 b=w.chromium.launch(channel='chrome');page=b.new_page();page.goto(p.resolve().as_uri());print(page.locator('#statusText').inner_text())
 page.evaluate("""document.body.className='guide';document.querySelector('h1').textContent='SysY 设计文档 ｜ 源码核对表（非提交稿）';document.querySelector('section:nth-of-type(5)').style.breakBefore='page'""")
 data=page.pdf(path=str(out/'源码核对表_非提交稿.pdf'),prefer_css_page_size=True,print_background=True)
 doc=fitz.open(stream=data,filetype='pdf')
 for j,pg in enumerate(doc):pg.get_pixmap(matrix=fitz.Matrix(.52,.52)).save(str(d/f'p{j}.png'));print(j,len(pg.get_text()))
 page.reload();page.evaluate("items.slice(1).forEach(x=>x.value='正文验证')");pdf=fitz.open(stream=page.pdf(prefer_css_page_size=True),filetype='pdf');t=''.join(pg.get_text() for pg in pdf);print(t.count('正文验证'),'chibicc' in t)
 b.close()
