# Native CUDA driver control. Keep both contexts alive until the library is unloaded.
param([ValidateSet('EAGER','LAZY')][string]$Mode, [switch]$LateContext)
$ErrorActionPreference = 'Stop'
if (!$Mode) {
    foreach ($item in 'EAGER','LAZY') {
        foreach ($late in $false, $true) {
            $extra = @()
            if ($late) { $extra += '-LateContext' }
            & (Get-Process -Id $PID).Path -NoProfile -File $PSCommandPath -Mode $item @extra
            if ($LASTEXITCODE) { throw "CUDA control failed for $item (late=$late)" }
        }
    }
    return
}
$env:CUDA_MODULE_LOADING = $Mode
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class LibraryContextProbe {
    const string Driver = "nvcuda.dll";
    const ulong Size = 128UL << 20;
    [DllImport(Driver)] static extern int cuInit(uint flags);
    [DllImport(Driver)] static extern int cuCtxCreate_v2(out IntPtr ctx, uint flags, int dev);
    [DllImport(Driver)] static extern int cuCtxSetCurrent(IntPtr ctx);
    [DllImport(Driver)] static extern int cuCtxDestroy_v2(IntPtr ctx);
    [DllImport(Driver)] static extern int cuModuleGetLoadingMode(out int mode);
    [DllImport(Driver)] static extern int cuMemGetInfo_v2(out ulong free, out ulong total);
    [DllImport(Driver)] static extern int cuLibraryLoadData(out IntPtr lib, string ptx,
        IntPtr jit, IntPtr values, uint count, IntPtr options, IntPtr args, uint length);
    [DllImport(Driver)] static extern int cuLibraryGetGlobal(out ulong ptr, out ulong bytes,
        IntPtr lib, string name);
    [DllImport(Driver)] static extern int cuLibraryUnload(IntPtr lib);
    [DllImport(Driver)] static extern int cuLibraryGetModule(out IntPtr module, IntPtr lib);
    [DllImport(Driver)] static extern int cuModuleGetGlobal_v2(out ulong ptr, out ulong bytes,
        IntPtr module, string name);
    [DllImport(Driver)] static extern int cuMemsetD8_v2(ulong ptr, byte value, ulong size);
    [DllImport(Driver)] static extern int cuMemcpyDtoH_v2(out byte value, ulong ptr, ulong size);
    [DllImport(Driver)] static extern int cuCtxSynchronize();

    static void Check(int rc) {
        if (rc != 0) throw new Exception("CUDA rc=" + rc);
    }

    static ulong Sample(string phase) {
        ulong free, total;
        Check(cuMemGetInfo_v2(out free, out total));
        Console.WriteLine("phase={0} free={1}", phase, free);
        return free;
    }

    static ulong Resolve(IntPtr lib) {
        ulong ptr, bytes;
        Check(cuLibraryGetGlobal(out ptr, out bytes, lib, "payload"));
        if (ptr == 0 || bytes != Size) throw new Exception("invalid global");
        return ptr;
    }

    static void Verify(IntPtr ctx, IntPtr lib, ulong expected, byte marker) {
        Check(cuCtxSetCurrent(ctx));
        ulong ptr = Resolve(lib);
        if (ptr != expected) throw new Exception("global moved in the same context");
        IntPtr module;
        Check(cuLibraryGetModule(out module, lib));
        ulong alias, length;
        Check(cuModuleGetGlobal_v2(out alias, out length, module, "payload"));
        if (alias != expected || length != Size) throw new Exception("module/global alias mismatch");
        byte actual;
        Check(cuMemcpyDtoH_v2(out actual, ptr, 1));
        if (actual != marker) throw new Exception("context data changed");
    }

    public static void Run(int expectedMode, bool late) {
        IntPtr a, b, lib, z = IntPtr.Zero;
        int mode;
        Check(cuInit(0));
        Check(cuModuleGetLoadingMode(out mode));
        if (mode != expectedMode) throw new Exception("loading mode mismatch");
        string ptx = ".version 7.0\n.target sm_60\n.address_size 64\n" +
            ".visible .global .align 16 .b8 payload[134217728];\n" +
            ".visible .entry touch() { .reg .b64 %rd; .reg .b32 %r; " +
            "mov.u64 %rd, payload; mov.u32 %r, 42; st.global.u32 [%rd], %r; ret; }\n";
        Check(cuCtxCreate_v2(out a, 0, 0));
        try {
            b = IntPtr.Zero;
            if (!late) Check(cuCtxCreate_v2(out b, 0, 0));
            try {
                Check(cuCtxSetCurrent(a));
                Sample("before");
                Check(cuLibraryLoadData(out lib, ptx, z, z, 0, z, z, 0));
                try {
                    Sample("loaded");
                    IntPtr firstModule;
                    Check(cuLibraryGetModule(out firstModule, lib));
                    Sample("A-module");
                    ulong pa = Resolve(lib);
                    Sample("A-resolved");
                    Check(cuMemsetD8_v2(pa, 17, Size));
                    Check(cuCtxSynchronize());
                    ulong unused, bytes;
                    int rc = cuLibraryGetGlobal(out unused, out bytes, lib, "absent");
                    if (rc != 500) throw new Exception("expected CUDA_ERROR_NOT_FOUND, got " + rc);
                    Verify(a, lib, pa, 17);
                    Sample("A-retry");
                    if (late) {
                        Check(cuCtxCreate_v2(out b, 0, 0));
                        Sample("B-created");
                    }
                    Check(cuCtxSetCurrent(b));
                    ulong pb = Resolve(lib);
                    Sample("B-resolved");
                    Check(cuMemsetD8_v2(pb, 29, Size));
                    Check(cuCtxSynchronize());
                    Verify(a, lib, pa, 17);
                    Verify(b, lib, pb, 29);
                    Sample("both-retried");
                    Check(cuCtxSetCurrent(a));
                    Check(cuCtxDestroy_v2(b));
                    b = IntPtr.Zero;
                    Verify(a, lib, pa, 17);
                    Sample("B-destroyed");
                    Check(cuCtxCreate_v2(out b, 0, 0));
                    Sample("replacement-created");
                    ulong replacement = Resolve(lib);
                    Sample("replacement-resolved");
                    Check(cuMemsetD8_v2(replacement, 43, Size));
                    Check(cuCtxSynchronize());
                    Verify(a, lib, pa, 17);
                    Verify(b, lib, replacement, 43);
                    Check(cuCtxSetCurrent(a));
                } finally { Check(cuLibraryUnload(lib)); }
                Check(cuCtxSynchronize());
                Sample("unloaded");
            } finally { if (b != IntPtr.Zero) Check(cuCtxDestroy_v2(b)); }
        } finally { Check(cuCtxDestroy_v2(a)); }
        Console.WriteLine("PASS mode=" + mode + " late=" + late);
    }
}
'@
$expected = if ($Mode -eq 'EAGER') { 1 } else { 2 }
[LibraryContextProbe]::Run($expected, $LateContext.IsPresent)
