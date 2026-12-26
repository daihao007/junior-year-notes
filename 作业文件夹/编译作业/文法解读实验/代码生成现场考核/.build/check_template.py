import os, zipfile, xml.etree.ElementTree as ET
ns = {'p':'http://schemas.openxmlformats.org/presentationml/2006/main','a':'http://schemas.openxmlformats.org/drawingml/2006/main'}
check = lambda node, name: node.find(name, ns)
def read(path):
    with zipfile.ZipFile(path) as z:
        assert z.testzip() is None
        pres = ET.fromstring(z.read('ppt/presentation.xml'))
        slide = ET.fromstring(z.read('ppt/slides/slide1.xml'))
        notes = ET.fromstring(z.read('ppt/notesSlides/notesSlide1.xml'))
    items = {}
    for shape in check(slide, 'p:cSld/p:spTree'):
        properties = check(shape, './/p:cNvPr')
        transform = check(shape, 'p:spPr/a:xfrm')
        if properties is None or transform is None:
            continue
        runs = []
        for run in shape.findall('.//a:r', ns):
            props = check(run, 'a:rPr')
            t = check(run, 'a:t')
            if t is None or not t.text:
                continue
            sizes = props.get('sz')
            latin = check(props, 'a:latin')
            east_asian = check(props, 'a:ea')
            runs.append((sizes, props.get('b', '0'), latin.get('typeface') if latin is not None else None, east_asian.get('typeface') if east_asian is not None else None))
        items[properties.get('name')] = (tuple(tuple(sorted(p.attrib.items())) for p in transform), tuple(runs), shape.tag, ''.join(t.text or '' for t in shape.findall('.//a:t', ns)))
    return check(pres, 'p:sldSz').attrib, items, notes

source_size, source, _ = read(os.environ['SYSY_REFERENCE_QA'])
draft_size, draft, notes = read(os.environ['SYSY_DRAFT_QA'])
assert all(source_size[k] == draft_size[k] for k in ('cx', 'cy'))
assert set(source) == set(draft), (set(source)-set(draft), set(draft)-set(source))
assert all(source[n][0] == draft[n][0] for n in source), [(n, source[n][0], draft[n][0]) for n in source if source[n][0] != draft[n][0]]
assert all(source[n][2] == draft[n][2] for n in source)
assert all(source[n][1] == draft[n][1] for n in source), [(n, source[n][1], draft[n][1]) for n in source if source[n][1] != draft[n][1]]
assert draft['标题'][3] == '代码生成实现流程（MIPS）'
notes_text = '\n'.join(t.text or '' for t in notes.findall('.//a:t',ns))
for expected in ('Notes', 'Sources', 'reserveFrame', 'writeMips', 't20'):
    assert expected in notes_text
print(f'All {len(draft)} editable shapes match the reference geometry, type, and text styles; slide notes present.')

