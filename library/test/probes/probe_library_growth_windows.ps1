# Native Windows control only. Each mode and API needs a fresh driver process.
param([ValidateSet('EAGER','LAZY')][string]$Mode,
      [ValidateSet('module','library')][string]$Entry)
$ErrorActionPreference = 'Stop'
if (!$Mode -and !$Entry) {
    foreach ($m in 'EAGER','LAZY') {
        foreach ($api in 'module','library') {
            & (Get-Process -Id $PID).Path -NoProfile -File $PSCommandPath -Mode $m -Entry $api
            if ($LASTEXITCODE) { throw "CUDA control failed for $m $api" }
        }
    }
    return
}
if (!$Mode -or !$Entry) { throw 'Specify both Mode and Entry, or neither.' }
$env:CUDA_MODULE_LOADING = $Mode
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativeGrowth {
    [DllImport("nvcuda.dll")] static extern int cuInit(uint f);
    [DllImport("nvcuda.dll")] static extern int cuDevicePrimaryCtxRetain(out IntPtr ctx,int dev);
    [DllImport("nvcuda.dll")] static extern int cuCtxSetCurrent(IntPtr ctx);
    [DllImport("nvcuda.dll")] static extern int cuModuleGetLoadingMode(out int m);
    [DllImport("nvcuda.dll")] static extern int cuMemGetInfo_v2(out ulong free,out ulong total);
    [DllImport("nvcuda.dll")] static extern int cuLibraryLoadData(out IntPtr lib,string src,IntPtr a,IntPtr b,uint n,IntPtr c,IntPtr d,uint k);
    [DllImport("nvcuda.dll")] static extern int cuLibraryGetGlobal(out ulong ptr,out ulong bytes,IntPtr lib,string name);
    [DllImport("nvcuda.dll")] static extern int cuLibraryUnload(IntPtr lib);
    [DllImport("nvcuda.dll")] static extern int cuModuleLoadData(out IntPtr lib,string src);
    [DllImport("nvcuda.dll")] static extern int cuModuleGetGlobal_v2(out ulong ptr,out ulong bytes,IntPtr lib,string name);
    [DllImport("nvcuda.dll")] static extern int cuModuleUnload(IntPtr lib);
    [DllImport("nvcuda.dll")] static extern int cuMemsetD8_v2(ulong p,byte v,ulong n);
    [DllImport("nvcuda.dll")] static extern int cuCtxSynchronize();
static void C(int r){if(r!=0)throw new Exception("CUDA rc="+r);}
static ulong F(){ulong f,t;
    C(cuMemGetInfo_v2(out f,out t));return f;}
public static void Run(bool lib, int expectedMode){
IntPtr ctx,h,z=IntPtr.Zero;int m;
    ulong p,n;
    C(cuInit(0));
    C(cuDevicePrimaryCtxRetain(out ctx,0));
    C(cuCtxSetCurrent(ctx));
    C(cuModuleGetLoadingMode(out m));
    if(m!=expectedMode)throw new Exception("loading mode mismatch");
    string src=".version 7.0\n.target sm_60\n.address_size 64\n.visible .global .align 16 .b8 payload[134217728];\n.visible .entry touch() {\n .reg .b64 %rd; .reg .b32 %r;\n mov.u64 %rd, payload; mov.u32 %r, 42; st.global.u32 [%rd], %r; ret; }\n";
    ulong a=F();
    if(lib)C(cuLibraryLoadData(out h,src,z,z,0,z,z,0));else C(cuModuleLoadData(out h,src));
    ulong b=F();
    if(lib)C(cuLibraryGetGlobal(out p,out n,h,"payload"));else C(cuModuleGetGlobal_v2(out p,out n,h,"payload"));
    ulong c=F();
    if(n!=134217728 || p==0)throw new Exception("layout");
    C(cuMemsetD8_v2(p,1,n));
    C(cuCtxSynchronize());
    ulong d=F();
    if(lib)C(cuLibraryUnload(h));else C(cuModuleUnload(h));
    C(cuCtxSynchronize());
    Console.WriteLine("lib="+lib+" mode="+m+" bytes="+n+" free="+a+","+b+","+c+","+d+","+F());}
}
'@

$expected = if ($Mode -eq 'EAGER') { 1 } else { 2 }
[NativeGrowth]::Run(($Entry -eq 'library'), $expected)
