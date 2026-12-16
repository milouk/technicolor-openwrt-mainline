/* rdmem (freestanding, MIPS o32, no libc). READ-ONLY: O_RDONLY|O_SYNC + PROT_READ.
 * usage: rdmem <phys_hex> <nwords_dec>  -> "addr: w0 w1 w2 w3" lines */
typedef unsigned long ul;
static long sys6(long n,long a,long b,long c,long d,long e,long f){
  register long v0 __asm__("$2")=n; register long a0 __asm__("$4")=a;
  register long a1 __asm__("$5")=b; register long a2 __asm__("$6")=c; register long a3 __asm__("$7")=d;
  __asm__ volatile(".set noreorder\n\taddiu $sp,$sp,-32\n\tsw %5,16($sp)\n\tsw %6,20($sp)\n\tsyscall\n\taddiu $sp,$sp,32\n\t.set reorder"
    : "+r"(v0),"+r"(a3) : "r"(a0),"r"(a1),"r"(a2),"r"(e),"r"(f)
    : "memory","$1","$3","$8","$9","$10","$11","$12","$13","$14","$15","$24","$25","hi","lo");
  return a3 ? -v0 : v0;
}
#define SYS_exit 4001
#define SYS_write 4004
#define SYS_open 4005
#define SYS_mmap2 4210
static void wr(const char*s,long n){ sys6(SYS_write,1,(long)s,n,0,0,0); }
static ul hx(const char*s){ ul v=0; for(;*s;s++){ char c=*s; v<<=4; v|= c<='9'?c-'0':(c|32)-'a'+10; } return v; }
static ul dc(const char*s){ ul v=0; for(;*s;s++) v=v*10+(*s-'0'); return v; }
static char *put8(char*p,ul v){ for(int i=7;i>=0;i--){ int d=(v>>(i*4))&15; *p++=d<10?'0'+d:'a'+d-10; } return p; }
int cmain(int argc,char**argv){
  if(argc<3){ wr("usage: rdmem phys_hex nwords\n",29); return 1; }
  ul pa=hx(argv[1]), n=dc(argv[2]), base=pa&~4095UL, off=pa-base, len=(off+n*4+4095)&~4095UL;
  long fd=sys6(SYS_open,(long)"/dev/mem",0x4010 /*O_RDONLY|O_SYNC*/,0,0,0,0);
  if(fd<0){ wr("open fail\n",10); return 2; }
  long m=sys6(SYS_mmap2,0,len,1 /*PROT_READ*/,1 /*MAP_SHARED*/,fd,base>>12);
  if(m<0 && m>-4096){ wr("mmap fail\n",10); return 3; }
  volatile unsigned *p=(volatile unsigned*)(m+off); char buf[64];
  for(ul i=0;i<n;i+=4){ char*q=buf; q=put8(q,pa+i*4); *q++=':';
    for(ul j=i;j<i+4&&j<n;j++){ *q++=' '; q=put8(q,p[j]); } *q++='\n'; wr(buf,q-buf); }
  return 0;
}
__asm__(".text\n.globl __start\n.type __start,@function\n__start:\n.set noreorder\n"
  "lw $4,0($sp)\n addiu $5,$sp,4\n addiu $sp,$sp,-32\n jal cmain\n nop\n move $4,$2\n li $2,4001\n syscall\n nop\n.set reorder\n");
