"""在独立目录编译、执行两种模式，比较完整输出并记录课程版 MARS 的统计结果。"""
import argparse
import csv
import json
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
SRC = ROOT / "词法分析"
FILES = "parser.c token.c syntax_tree.c error_list.c symbol.c semantic.c ir.c ir_gen.c optimize.c mips.c"
BANNER = b"MARS 2026-BUAA  Copyright 2003-2014 Pete Sanderson and Kenneth Vollmar\n\n"

# 各例的第二项是程序的标准输入，第三项是手算结果。保持源码可直接复现。
CHECKS = {
    "pick": ("""int pick(char ch, int a[]) { int x=a[0]+(int)ch; return x; }
int main(){int a[1]={2}; printf("%d\\n",pick('A',a)); return 0;}""", "", "67"),
    "recursion": ("""int fib(int n){if(n<2){return n;} return fib(n-1)+fib(n-2);}
int main(){printf("%d",fib(10));return 0;}""", "", "55"),
    "args": ("""int inc(int x){return x+1;}
int f(int a,int b,int c,int d,int e,int g,int h){
  return a+2*b+3*c+4*d+5*e+6*g+7*h;}
int main(){int x=get_int();printf("%d",f(x,inc(x),3,4,5,6,inc(6)));return 0;}""","1\n","140"),
    "spill": ("""int f(int a[],int b[]){a[0]=a[0]+2; return b[0];}
int main(){int a[8]={1,2,3,4,5,6,7,8};
printf("%d%d%d%d%d%d%d%d %d %d",a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],f(a,a),a[0]);
return 0;}""","","12345678 3 3"),
    "charWrap": ("""int main(){char x=(char)get_int(); char y=(char)10;
char z=x+y;printf("%d %d %d",(int)z,(int)(x+y),(int)(-x));return 0;}""","250\n","4 4 6"),
    "signed": ("""int main(){int n=get_int();
printf("%d %d %d %d %d %d",n/8,n%8,n/32768,n%32768,n/3,n%3);return 0;}""",
               "-32771\n","-4096 -3 -1 -3 -10923 -2"),
    "effects": ("""int g=0; int inc(){g=g+1;return g;}
int main(){int x=get_int(); x=inc();x=get_int();
if(0&&inc()){g=9;} if(1||inc()){g=g+1;} printf("%d %d",x,g);return 0;}""","5\n8\n","8 2"),
    "large": ("""int main(){int a[9000]; int i=get_int(); a[i]=17;
printf("%d %d",a[i],i);return 0;}""","8999\n","17 8999"),
    "loop": ("""int main(){int i=0;int total=0;while(i<8){i=i+1;
switch(i%3){case 0:continue;case 1:total=total+1;default:total=total+i;}}
printf("%d %d",i,total);return 0;}""","","8 30"),
    "shared": ("""int h(int x){static int n=0;n=n+1;return x+n;}
int main(){int i=0;int s=0;while(i<5){s=s+h(i);i=i+1;}printf("%d",s);return 0;}""","","25"),
    "cse": ("""int main(){int x=get_int();int y=get_int();int a=x*y;int b=y*x;
x=x+1;printf("%d %d %d",a,b,x*y);return 0;}""","3\n4\n","12 12 16"),
    "strings": ("""int main(){char s[8];get_string(s,8);printf("%s",s);return 0;}""","Hello\n","Hello"),
    "million": ("""int main(){int i=0;int s=0;while(i<1000){int j=0;
while(j<1000){s=s+i;j=j+1;}i=i+1;}printf("%d",s);return 0;}""","","499500000"),
    "variable": ("""int main(){int n=get_int();int i=0;int sum=0;
while(i<n){sum=sum+i;i=i+1;}printf("%d",sum);return 0;}""","1000\n","499500"),
    "zeroTrip": ("""int main(){int i=get_int();int sum=1;while(i<0){
sum=sum+i;i=i+1;}printf("%d %d",sum,i);return 0;}""","3\n","1 3"),
    "oddLoop": ("""int main(){int i=-5;int s=0;while(i<10){s=s+i;i=i+1;}
printf("%d %d",s,i);return 0;}""","","30 10"),
    "skip": ("""int main(){int i=0;int sum=0;while(i<20){i=i+1;if(i==3){continue;}
if(i==14){break;}sum=sum+i;}printf("%d %d",sum,i);return 0;}""","","88 14"),
    "change": ("""int main(){int i=0;int n=16;int s=0;while(i<n){
i=i+1;n=n-1;s=s+i;}printf("%d %d %d",i,n,s);return 0;}""","","8 8 36"),
    "sideCondition": ("""int g=0;int tick(){g=g+1;return g;}
int main(){int i=0;while(i<9&&tick()<4){i=i+1;}printf("%d %d",i,g);return 0;}""","","3 4"),
    "step": ("""int main(){int i=0;int a[3]={1,2,3};int s=0;
while(i<12){s=s+a[i%3];i=i+2;}printf("%d %d",s,i);return 0;}""","","12 12"),
    "sameValue": ("""int main(){int x=get_int();int y=x;int z=0;while(z<8){
x=x+y;z=z+1;}printf("%d %d",x,y);return 0;}""","3\n","27 3"),
    "offsetSum": ("""int main(){int i=get_int();int n=get_int();int s=9;
while(i<n){s=s+i;i=i+1;}printf("%d %d",s,i);return 0;}""","-11\n8\n","-29 8"),
    "nearMin": ("""int main(){int i=get_int();int n=get_int();int s=0;
while(i<n){s=s+i;i=i+1;}printf("%d %d",s,i);return 0;}""",
                "-2147483648\n-2147483638\n","45 -2147483638"),
    "nearMax": ("""int main(){int i=get_int();int n=get_int();int s=0;
while(i<n){s=s+i;i=i+1;}printf("%d %d",s,i);return 0;}""",
                "2147483637\n2147483647\n","-65 2147483647"),
    "overflowSum": ("""int main(){int i=0;int n=get_int();int s=0;
while(i<n){s=s+i;i=i+1;}printf("%d %d",s,i);return 0;}""","100000\n","704982704 100000"),
    "arrayScan": ("""int a[1024];int main(){int i=0;int s=9;
while(i<1024){a[i]=i;i=i+1;}i=3;while(i<1024){s=s+a[i];i=i+1;}
printf("%d %d",s,i);return 0;}""","","523782 1024"),
    "scanParam": ("""int sum(int a[], int i, int n){int s=0;while(i<n){
s=s+a[i];i=i+1;}return s;}int main(){int a[16]={1,2,3,4,5,6,7,8};
printf("%d %d",sum(a,2,14),sum(a,12,1));return 0;}""","","33 0"),
    "doubleSum": ("""int main(){int i=0;int n=get_int();int s=1;
while(i<n){s=s+s;i=i+1;}printf("%d",s);return 0;}""","10\n","1024"),
    "inlineOrder": ("""int g=0; int next(){g=g+1;return g;}
int combine(int a,int b){return a*100+b*10+a;}
int main(){int z=combine(next(),next());printf("%d %d",z,g);return 0;}""","","121 2"),
    "inlineChar": ("""char twice(char ch){return ch+ch;} int main(){
char x=(char)get_int();printf("%d %d",(int)twice(x),(int)twice(twice(x)));return 0;}""","200\n","144 32"),
    "aliasStore": ("""int read(int a[],int b[]){int old=a[0];b[0]=9;
return old*100+a[0];} int main(){int a[1]={2};int b[1]={3};
int x=read(a,b);int y=read(a,a);printf("%d %d %d",x,y,b[0]);return 0;}""","","202 209 9"),
    "globalChange": ("""int lim=6;void dec(){lim=lim-1;}
int main(){int i=0;while(i<lim){dec();i=i+1;}printf("%d %d",lim,i);return 0;}""","","3 3"),
    "argGap": ("""int n=6;int f(int unused,int x,int unused2,int y){
int i=0;int s=0;while(i<n){s=s+x*y;i=i+1;}return s;}
int main(){printf("%d",f(1,2,3,4));return 0;}""","","48"),
    "cacheGlobal": ("""int a[100];int n=100;int f(int x){
int i=0;int s=0;while(i<n){s=s+a[i]*x;i=i+1;}return s;}
int main(){int i=0;while(i<n){a[i]=i;i=i+1;}int s=f(2);n=50;
printf("%d %d",s,f(3));return 0;}""","","9900 3675"),
    "inlineIndex": ("""int get(int arr[],int x,int y){return arr[x*4+y];}
void set(int arr[],int x,int y,int v){arr[x*4+y]=v;}
int main(){int a[64];int i=0;int s=0;while(i<16){set(a,i,1,i);
s=s+get(a,i,1);i=i+1;}printf("%d",s);return 0;}""","","120"),
    "earlyGlobal": ("""int g=3;int f(int n){int i=0;while(i<n){g=g+2;
if(i==3){return g+1;}i=i+1;}return g;}int main(){int a=f(8);
int b=f(2);printf("%d %d %d",a,b,g);return 0;}""","","12 15 15"),
    "staticLoop": ("""int f(int n){static int t=1;int i=0;while(i<n){
t=t+1;i=i+1;}return t;}int main(){printf("%d %d",f(5),f(9));return 0;}""","","6 15"),
    "fillParam": ("""void fill(int a[],int start,int end,int v){while(start<end){
a[start]=v;start=start+1;}}int main(){int a[64]={0};fill(a,1,63,7);
fill(a,30,20,11);printf("%d %d %d %d",a[0],a[30],a[62],a[63]);return 0;}""","","0 7 7 0"),
    "idxDepend": ("""int main(){int a[10];int i=0;int s=0;while(i<10){
a[i]=i+2;i=i+1;}i=0;while(i<10){s=s+a[i];i=i+1;}printf("%d",s);return 0;}""","","65"),
}

def quotient_cases():
    """手算有符号除法，避免用 Python 的向下取整直接对照负数。"""
    numbers = [-2147483648, -2147483647, -123456789, -97, -7, -1, 0, 1, 7,
               97, 123456789, 2147483646, 2147483647]
    divisors = [3, -3, 5, 7, -10, 31, 127, 255, 32767, -65537, 1000000007,
                1073741825, 2147483647]
    body, lines = [], []
    for d in divisors:
        body.append('printf("%d %d\\n",x/(' + str(d) + '),x%(' + str(d) + '));')
    for x in numbers:
        for d in divisors:
            q = (abs(x) // abs(d)) * (-1 if (x < 0) != (d < 0) else 1)
            lines.append(f"{q} {x - q*d}")
    code = "int main(){int i=0;int x;while(i<" + str(len(numbers)) + "){x=get_int();"
    return code + "".join(body) + "i=i+1;}return 0;}", "".join(f"{x}\n" for x in numbers), "\n".join(lines)


CHECKS["division"] = quotient_cases()


def load_cases(folder):
    cases = {}
    for i in range(1, 21):
        case = folder / f"testcase{i}"
        cases[f"A{i}"] = tuple((case / f"{key}.txt").read_bytes() for key in ("testfile", "in", "ans"))
    for i in range(1, 7):
        cases[f"repo{i}"] = tuple((ROOT / f"{key}{i}.txt").read_bytes()
                                  for key in ("testfile", "input", "output"))
    sample = ROOT / "tmp" / "MIPS题面样例"
    if (sample / "testfile.txt").exists():
        cases["sample"] = tuple((sample / f"{key}.txt").read_bytes()
                                for key in ("testfile", "input", "output"))
    for name, values in CHECKS.items():
        cases[name] = tuple(s.encode("utf-8") for s in values)
    return cases


def run(case, data, exe, jar):
    code, stdin, answer = data
    outputs, metrics = [], []
    for mode in ("no-opt", "opt"):
        work = exe.parent / case / mode
        work.mkdir(parents=True)
        (work / "testfile.txt").write_bytes(code)
        subprocess.run([exe, "--" + mode], cwd=work, stdin=subprocess.DEVNULL,
                       check=True, timeout=30)
        errors = (work / "error.txt").read_bytes()
        if errors:
            raise ValueError((case, mode, errors))
        result = subprocess.run(["java", "-jar", jar, "mips.txt"], cwd=work,
                                input=stdin, capture_output=True, check=True, timeout=90)
        output = result.stdout.replace(b"\r\n", b"\n").removeprefix(BANNER)
        if result.stderr or output.rstrip(b"\n") != answer.replace(b"\r\n", b"\n").rstrip(b"\n"):
            raise ValueError((case, mode, result.stderr[:300], output[:300], answer[:300]))
        outputs.append(result.stdout)
        stats = json.loads((work / "instruction_statistics.json").read_bytes())
        metrics.append((stats["finalCycles"], stats["totalInstructionCount"],
                        stats["items"]["Memory"]["instructionCount"],
                        stats["items"]["Divide"]["instructionCount"]))
    if outputs[0] != outputs[1]:
        raise ValueError(f"{case} 两种模式的原始输出不一致")
    before, after = metrics
    return [case, before[0], after[0], f"{1 - after[0] / before[0]:.4%}",
            *before[1:], *after[1:]]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("public", type=Path, help="含 testcase1 到 testcase20 的目录")
    ap.add_argument("--jar", type=Path, default=SRC / "mars-2026-BUAA.jar")
    ap.add_argument("--out", type=Path, default=HERE / "复测")
    opts = ap.parse_args()
    cases = load_cases(opts.public)
    opts.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mips-verify-") as temp:
        exe = Path(temp) / "compiler.exe"
        subprocess.run(["gcc", "-Wall", "-Wextra", "-Werror", "-std=c11",
                        *FILES.split(), "-o", exe], cwd=SRC, check=True)
        with ThreadPoolExecutor(4) as pool:
            rows = list(pool.map(lambda k: run(k, cases[k], exe, opts.jar.resolve()), cases))
        # 用未传参数的入口再编译一次，保证平台默认走优化路径。
        (exe.parent / "testfile.txt").write_bytes(cases["A14"][0])
        subprocess.run([exe], cwd=exe.parent, check=True, stdin=subprocess.DEVNULL, timeout=30)
        for file in ("ir.txt", "mips.txt"):
            if (exe.parent / file).read_bytes() != (exe.parent / "A14" / "opt" / file).read_bytes():
                raise ValueError("默认模式与 --opt 不一致")
        with ZipFile(opts.out / "testfile14_24373468_戴昊.zip", "w", ZIP_DEFLATED) as z:
            for mode, label in (("no-opt", "优化前"), ("opt", "优化后")):
                for source, kind in (("ir.txt", "中间代码"), ("mips.txt", "目标代码")):
                    z.write(exe.parent / "A14" / mode / source,
                            f"testfile14_24373468_戴昊_{label}{kind}.txt")
        with (opts.out / "FinalCycles.csv").open("w", encoding="utf-8-sig", newline="") as f:
            w = csv.writer(f)
            w.writerow(["用例", "优化前周期", "优化后周期", "周期降幅", "原指令数", "原访存数", "原除法数",
                        "现指令数", "现访存数", "现除法数"])
            w.writerows(rows)
        print(f"PASS {len(rows)} cases x 2 modes, default = --opt for A14")


if __name__ == "__main__":
    main()
