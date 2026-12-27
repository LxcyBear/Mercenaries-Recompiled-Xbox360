/* K1-RS16 host test: runs the staged NtReadFile and KeDelayExecutionThread
   bodies (extracted to rs16_extract.inl) against a real file. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void (*recomp_func_t)(void);
static uint32_t g_eax,g_ebx,g_ecx,g_edx,g_esi,g_edi,g_esp,g_seh_ebp;
#define eax g_eax
#define ebx g_ebx
#define ecx g_ecx
#define edx g_edx
#define esi g_esi
#define edi g_edi
static int s_accessFault;
static BYTE* g_ram;
static BYTE* guest_ptr(DWORD a, DWORD n)
{ return a >= 0x10000u && a < 0x04000000u && n <= 0x04000000u - a ? g_ram + a : NULL; }
static uint32_t GUEST_READ32(uint32_t a)
{ BYTE* p = guest_ptr(a,4); if (!p) { s_accessFault=1; return 0; } return *(uint32_t*)p; }
static BYTE GUEST_READ8(uint32_t a)
{ BYTE* p = guest_ptr(a,1); if (!p) { s_accessFault=1; return 0; } return *p; }
static void GUEST_WRITE32(uint32_t a, uint32_t v)
{ BYTE* p = guest_ptr(a,4); if (!p) { s_accessFault=1; return; } *(uint32_t*)p = v; }
struct BoundaryStop { int kind; uint32_t target; };
enum { PHASE4C_BOUNDARY_KERNEL_FRAME=1, PHASE4C_BOUNDARY_GUEST_FAULT,
       PHASE4C_BOUNDARY_STORAGE_IO, PHASE4C_BOUNDARY_ICALL_SAFE };
static void phase4c_escape(int k, uint32_t t, uint32_t) { BoundaryStop e={k,t}; throw e; }
static void trace(const char* s) { if (strstr(s,"FENCE")) puts(s); }
static uint32_t phase4c_current_caller() { return 0; }
static HANDLE s_file;
static uint32_t phase6ct_read_handle_options(uint32_t) { return 0; }
static HANDLE phase5c_read_native_handle(uint32_t h) { return h==0x48000006u ? s_file : NULL; }
static const char* phase5b_read_handle_path(uint32_t) { return "game:\\locked.dsk"; }
static int phase5d_string_equal_ci(const char* a, const char* b) { return !_stricmp(a,b); }
static int phase5h_seek_absolute(HANDLE h, uint32_t lo, uint32_t hi)
{ LARGE_INTEGER v; v.LowPart=lo; v.HighPart=(LONG)hi; return SetFilePointerEx(h,v,NULL,FILE_BEGIN); }
#define PHASE5AQ_PARTITION0_CONFIG_SIZE 512u
static BYTE s_phase5bbPartition0Config[512];
static uint32_t s_phase5bbPartition0RawReadCount,s_phase5bbPartition0RawReadBytes,
 s_phase5hNtReadFileCallCount,s_phase5hNtReadFileSuccessCount,s_phase6ctAsyncReadCalls,
 s_phase6ctAsyncReadSuccesses,s_phase6ctAsyncPendingReturns,s_phase6ctAsyncLastHandle,
 s_phase6ctAsyncLastOptions,s_phase6ctAsyncLastContext,s_phase6ctAsyncLastIoStatus,
 s_phase6ctAsyncLastBytes,s_phase6ctAsyncLastReturn;
static recomp_func_t phase4c_lookup_pack_func(uint32_t va);
#include "rs16_extract.inl"

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n",__LINE__,#c); ++s_fail; } } while(0)
static const uint32_t TOP=0x008BE000u, OV=0x00424D08u, BUF=0x01000000u;
static uint32_t s_calls,s_bytes,s_ov,s_chain,s_next;

static uint32_t read_file(uint32_t cb, uint32_t ov, uint32_t buf, uint32_t len, uint32_t off,
                          uint32_t ev=0, uint32_t apc=0x800000E8u)
{
    const uint32_t keep=g_esp, off_va=keep-8u, call=off_va-36u;
    const uint32_t w[9]={0,0x48000006u,ev,apc,cb,ov,buf,len,off_va};
    GUEST_WRITE32(off_va,off); GUEST_WRITE32(off_va+4u,0);
    for (int i=0;i<9;++i) GUEST_WRITE32(call+4u*i,w[i]);
    g_esp=call; phase5h_nt_read_file(off_va);
    CHECK(g_esp==off_va); g_esp=keep; return g_eax;
}
static uint32_t sleep_ex(int alertable)
{
    const uint32_t keep=g_esp, t=keep-8u, call=t-16u;
    GUEST_WRITE32(t,0); GUEST_WRITE32(t+4u,0);
    GUEST_WRITE32(call,0); GUEST_WRITE32(call+4u,1);
    GUEST_WRITE32(call+8u,alertable); GUEST_WRITE32(call+12u,t);
    g_esp=call; phase6bt_ke_delay_execution_thread(t);
    CHECK(g_esp==t); g_esp=keep; return g_eax;
}
static void completion()   /* models a guest ret-12 callback that streams on */
{
    CHECK(GUEST_READ32(g_esp+4u)==0u);
    s_bytes=GUEST_READ32(g_esp+8u); s_ov=GUEST_READ32(g_esp+12u); ++s_calls;
    if (s_chain) { --s_chain; s_next+=0x8000u; read_file(0x00221F00u,OV,BUF,0x8000u,s_next); }
    g_ebx=0xDEAD; g_esp+=16u;
}
static recomp_func_t phase4c_lookup_pack_func(uint32_t va)
{ return va==0x00221F00u || va==0x00217E50u ? completion : NULL; }
template<class F> static int escapes(F f, uint32_t target)
{ const uint32_t k=g_esp; try { f(); } catch (BoundaryStop& e) { g_esp=k; return e.target==target; } return 0; }

int main(int, char** argv)
{
    const uint32_t size=0x00300000u+0x1234u; DWORD n;
    g_ram=(BYTE*)VirtualAlloc(NULL,0x04000000u,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    s_file=CreateFileA(argv[1],GENERIC_READ|GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_FLAG_DELETE_ON_CLOSE,NULL);
    if (!g_ram || s_file==INVALID_HANDLE_VALUE) { puts("FAIL setup"); return 2; }
    BYTE* data=new BYTE[size]; for (uint32_t i=0;i<size;++i) data[i]=(BYTE)(i*2654435761u>>24);
    WriteFile(s_file,data,size,&n,NULL); g_esp=TOP; g_ebx=7;

    /* the 19th console read, then no delivery until an alertable wait */
    CHECK(read_file(0x00221F00u,OV,0x01AEA300u,233472u,0x00120000u)==0x103u);
    CHECK(!memcmp(g_ram+0x01AEA300u,data+0x120000u,233472u));
    CHECK(sleep_ex(0)==0u && s_calls==0u);
    CHECK(sleep_ex(1)==0xC0u && s_calls==1u);
    CHECK(s_bytes==233472u && s_ov==OV && g_ebx==7u);
    CHECK(sleep_ex(1)==0u && s_calls==1u);

    /* 80 chained reads: more than the old 64-APC lifetime cap */
    s_calls=0; s_chain=79; s_next=0;
    read_file(0x00221F00u,OV,BUF,0x8000u,0u);
    for (int i=0;i<80;++i) CHECK(sleep_ex(1)==0xC0u);
    CHECK(s_calls==80u && s_k1rs16Count==0u && sleep_ex(1)==0u);
    CHECK(!memcmp(g_ram+BUF,data+79u*0x8000u,0x8000u));

    /* two outstanding: FIFO, and the second retail completion routine */
    read_file(0x00221F00u,OV,BUF,4096u,0u); read_file(0x00217E50u,OV+0x50u,BUF+4096u,2048u,4096u);
    CHECK(sleep_ex(1)==0xC0u && s_ov==OV && s_bytes==4096u);
    CHECK(sleep_ex(1)==0xC0u && s_ov==OV+0x50u && s_bytes==2048u);

    /* short read completes; read past EOF errors without a completion */
    s_calls=0;
    CHECK(read_file(0x00221F00u,OV,BUF,0x8000u,0x00300000u)==0x103u);
    CHECK(sleep_ex(1)==0xC0u && s_bytes==0x1234u && s_calls==1u);
    CHECK(read_file(0x00221F00u,OV,BUF,4096u,0x00400000u)==0xC0000011u);
    CHECK(sleep_ex(1)==0u && s_calls==1u);

    /* fences kept: event form, unknown APC routine, untranslated completion */
    CHECK(escapes([]{read_file(0x00221F00u,OV,BUF,4096u,0u,0x44u);},0x800000DBu));
    CHECK(escapes([]{read_file(0x00221F00u,OV,BUF,4096u,0u,0u,0x00123456u);},0x800000DBu));
    CHECK(escapes([]{read_file(0x00999999u,OV,BUF,4096u,0u);},0x800000DBu));
    CHECK(s_k1rs16Count==0u);
    /* queue bound */
    for (int i=0;i<32;++i) read_file(0x00221F00u,OV,BUF,4096u,0u);
    CHECK(escapes([]{read_file(0x00221F00u,OV,BUF,4096u,0u);},0x800000DBu));
    CloseHandle(s_file);
    printf("[K1-RS16] HOST TEST %s failures=%d\n",s_fail?"FAILED":"PASS",s_fail);
    return s_fail!=0;
}
