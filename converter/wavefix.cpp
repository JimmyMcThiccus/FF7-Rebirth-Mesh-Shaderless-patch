// wavefix: repair a shader whose DXIL entry point declares a wave width the GPU cannot run.
//   wavefix scan <in.dxil>              report the declared wave size and whether a repair is safe
//   wavefix fix  <in.dxil> <out.dxil>   rewrite it to the device's minimum wave size, then re-sign
//
// THE PROBLEM. GPUs without mesh shader support are often also older than the wave32 era: AMD GCN
// (Vega and earlier) reports D3D12_FEATURE_D3D12_OPTIONS1.WaveLaneCountMin = 64 and cannot run a
// shader declared for a 32-wide wave. Such a shader is refused outright --
//     ID3D12Device::CreateComputeShader: Shader wants wave lane count of 32 but minimum wave lane
//     count for device is 64
// -- and a game that does not expect the failure dies. FF7 Rebirth's own `InjectCompoundLightCS` is
// one of them. Measured on an RX Vega 56: original shader E_INVALIDARG, repaired shader created
// (0x00000000) with nothing else changed.
//
// WHY REWRITING IS SAFE *ONLY* WHEN THE SHADER IS WAVE-INSENSITIVE -- AND WHY THIS TOOL DECIDES THAT
// RATHER THAN ASSUMING IT. The wave width only changes results through wave-, quad- and
// derivative-based intrinsics. Every such name is scanned for, and a shader that mentions any of them
// is REFUSED with exit code 3, because silently rewriting one would change what it computes instead
// of fixing a crash. The game's affected shaders contain none, so for them the rewrite is
// semantics-preserving -- and that is a measurement this tool makes, not a claim it trusts.
//
// THE FIELD IS IN THE BITCODE, NOT IN THE CONTAINER. `WaveSize=32` shows up in the PSV0 chunk, but
// PSV0 is derived: the value lives in the entry point's property list as metadata tag 11
//     !26 = !{i32 0, i64 8388608, i32 4, !27, i32 11, !28, i32 5, !29}
//     !28 = !{i32 32}        <- tag 11 = wave size
// so this tool disassembles, edits that one node and reassembles. Editing PSV0 in place was tried
// first and the validator rejected the result ("DXIL container mismatch for 'PSVRuntimeInfo'"),
// because the container and the module then disagree.
//
// USES dxcompiler.dll FROM NEXT TO THE EXE (the release puts it in meshemu\tools). Signing is
// mandatory: an edited container that is not re-signed is rejected as corrupt.
//
// NO ATL: the COM pointers are released through a small RAII holder, so this builds with the plain
// Windows SDK that the rest of the patch already requires.
#include <windows.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// Releases a COM pointer at scope exit. Stands in for CComPtr so this tool does not need ATL.
template <typename T>
class Com {
public:
    Com() = default;
    ~Com() { reset(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;

    T** put() {
        reset();
        return &p_;
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }

    void reset() {
        if (p_) {
            p_->Release();
            p_ = nullptr;
        }
    }

private:
    T* p_ = nullptr;
};

std::wstring exeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

void printErrors(IDxcOperationResult* r) {
    Com<IDxcBlobEncoding> err;
    if (SUCCEEDED(r->GetErrorBuffer(err.put())) && err && err->GetBufferSize() > 1)
        fprintf(stderr, "%.*s\n", (int)err->GetBufferSize(), (const char*)err->GetBufferPointer());
}

bool readAll(const char* path, std::vector<char>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    const bool ok = n <= 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

// Any of these makes the wave width part of the arithmetic. The list is deliberately generous: a
// false positive only refuses a repair that might have been safe, while a false negative changes
// pixels silently.
const char* const kWaveSensitive[] = {
    "waveGetLaneIndex", "waveGetLaneCount", "waveActiveAllTrue", "waveActiveAnyTrue",
    "waveActiveBallot", "waveActiveCountBits", "waveActiveMax", "waveActiveMin", "waveActiveProduct",
    "waveActiveSum", "waveAll", "waveAny", "waveReadLaneAt", "waveReadLaneFirst", "wavePrefix",
    "waveIsFirstLane", "waveMatch", "waveMultiPrefix", "WaveReadLane", "WaveGetLane",
    "QuadReadLaneAt", "QuadReadAcrossX", "QuadReadAcrossY", "QuadReadAcrossDiagonal",
    "quadReadLane", "quadAny", "quadAll", "quadReadAcross",
    "Derivatives", "derivFine", "derivCoarse", "ddx", "ddy", "fwidth",
};

struct Analysis {
    bool found = false;               // a tag-11 wave size is present
    int waveSize = 0;                 // its value
    std::string metaRef;              // the metadata node number that holds it
    const char* sensitive = nullptr;  // first wave-sensitive intrinsic found, if any
};

// Locates the wave size the way the DXIL spec does: the entry point property list names its metadata
// node with tag 11, and the node holds the number.
Analysis analyse(const std::vector<char>& ir) {
    Analysis a;
    const std::string text(ir.begin(), ir.end());

    size_t pos = 0;
    while ((pos = text.find("i32 11, !", pos)) != std::string::npos) {
        const size_t b = pos + 9;
        size_t e = b;
        while (e < text.size() && isdigit((unsigned char)text[e])) ++e;
        if (e > b) {
            a.metaRef = text.substr(b, e - b);
            break;
        }
        pos = e;
    }
    if (a.metaRef.empty()) return a;

    const std::string key = "!" + a.metaRef + " = !{i32 ";
    const size_t at = text.find(key);
    if (at == std::string::npos) return a;
    const size_t vb = at + key.size();
    size_t ve = vb;
    while (ve < text.size() && isdigit((unsigned char)text[ve])) ++ve;
    if (ve == vb) return a;

    a.found = true;
    a.waveSize = atoi(text.substr(vb, ve - vb).c_str());

    for (const char* name : kWaveSensitive) {
        if (text.find(name) != std::string::npos) {
            a.sensitive = name;
            break;
        }
    }
    return a;
}

// The device's minimum wave width, which is what a repair has to reach. Queried rather than assumed:
// 32 means no repair is needed, 64 means GCN-class hardware.
UINT minWaveLaneCount(ID3D12Device* dev) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1)))) return 0;
    return o1.WaveLaneCountMin;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        fprintf(stderr, "usage: wavefix scan <in.dxil>\n"
                        "       wavefix fix  <in.dxil> <out.dxil>\n");
        return 2;
    }
    const std::string mode = argv[1];

    const HMODULE comp = LoadLibraryW((exeDir() + L"dxcompiler.dll").c_str());
    if (!comp) {
        fprintf(stderr, "dxcompiler.dll not found next to wavefix.exe\n");
        return 1;
    }
    auto create = (DxcCreateInstanceProc)GetProcAddress(comp, "DxcCreateInstance");
    if (!create) {
        fprintf(stderr, "no DxcCreateInstance\n");
        return 1;
    }

    Com<IDxcUtils> utils;
    Com<IDxcCompiler3> compiler;
    Com<IDxcAssembler> assembler;
    Com<IDxcValidator> validator;
    if (FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(utils.put()))) ||
        FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.put()))) ||
        FAILED(create(CLSID_DxcAssembler, IID_PPV_ARGS(assembler.put()))) ||
        FAILED(create(CLSID_DxcValidator, IID_PPV_ARGS(validator.put())))) {
        fprintf(stderr, "DxcCreateInstance failed\n");
        return 1;
    }

    std::vector<char> container;
    if (!readAll(argv[2], container) || container.empty()) {
        fprintf(stderr, "cannot read %s\n", argv[2]);
        return 1;
    }

    // Disassemble to LLVM text: the wave size exists only as metadata, so text is the only
    // representation this tool can edit correctly.
    const DxcBuffer buf = {container.data(), container.size(), 0};
    Com<IDxcResult> dr;
    if (FAILED(compiler->Disassemble(&buf, IID_PPV_ARGS(dr.put()))) || !dr) {
        fprintf(stderr, "disassembly failed\n");
        return 1;
    }
    HRESULT st = E_FAIL;
    dr->GetStatus(&st);
    if (FAILED(st)) {
        fprintf(stderr, "disassembly failed\n");
        printErrors(dr.get());
        return 1;
    }
    Com<IDxcBlobUtf8> textOut;
    dr->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(textOut.put()), nullptr);
    if (!textOut || !textOut->GetBufferSize()) {
        fprintf(stderr, "disassembly produced nothing\n");
        return 1;
    }
    const std::vector<char> ir(textOut->GetStringPointer(),
                               textOut->GetStringPointer() + textOut->GetBufferSize());

    const Analysis a = analyse(ir);
    if (!a.found) {
        printf("no wave-size declaration: nothing to repair\n");
        return 0;
    }
    printf("declared wave size %d", a.waveSize);
    if (a.sensitive) printf(", but uses %s", a.sensitive);
    printf("\n");

    if (mode == "scan") {
        printf("%s\n", a.sensitive ? "NOT SAFE to rewrite: the shader is wave-sensitive"
                                   : "safe to rewrite: no wave/quad/derivative intrinsic");
        return 0;
    }
    if (a.sensitive) {
        fprintf(stderr, "refusing: %s depends on the wave width, so rewriting it would change results\n",
                a.sensitive);
        return 3;
    }

    // Target = the device's minimum. Without a device (a bare run on a machine that cannot create
    // one) 64 is the conservative choice: it is the wider of the two common minimums, and a shader
    // that runs at 64 runs anywhere this repair is needed.
    UINT target = 64;
    {
        Com<ID3D12Device> dev;
        if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_1, IID_PPV_ARGS(dev.put()))) && dev) {
            const UINT mn = minWaveLaneCount(dev.get());
            if (mn >= 32) target = mn;
        }
    }
    if ((int)target == a.waveSize) {
        printf("already %u: nothing to repair\n", target);
        return 0;
    }

    // Rewrite that ONE metadata node and nothing else.
    std::string s(ir.begin(), ir.end());
    const std::string from = "!" + a.metaRef + " = !{i32 " + std::to_string(a.waveSize) + "}";
    const std::string to = "!" + a.metaRef + " = !{i32 " + std::to_string(target) + "}";
    const size_t at = s.find(from);
    if (at == std::string::npos) {
        fprintf(stderr, "could not locate %s\n", from.c_str());
        return 1;
    }
    s.replace(at, from.size(), to);
    printf("%s -> %s\n", from.c_str(), to.c_str());

    Com<IDxcBlobEncoding> src;
    if (FAILED(utils->CreateBlob(s.data(), (UINT32)s.size(), DXC_CP_UTF8, src.put()))) {
        fprintf(stderr, "CreateBlob failed\n");
        return 1;
    }
    Com<IDxcOperationResult> ar;
    if (FAILED(assembler->AssembleToContainer(src.get(), ar.put())) || FAILED(ar->GetStatus(&st)) || FAILED(st)) {
        fprintf(stderr, "assembly failed\n");
        if (ar) printErrors(ar.get());
        return 1;
    }
    Com<IDxcBlob> rebuilt;
    ar->GetResult(rebuilt.put());

    // Sign in place: an edited container that is not re-signed is rejected as corrupt.
    Com<IDxcOperationResult> vr;
    if (FAILED(validator->Validate(rebuilt.get(), DxcValidatorFlags_InPlaceEdit, vr.put())) ||
        FAILED(vr->GetStatus(&st)) || FAILED(st)) {
        fprintf(stderr, "validation failed\n");
        if (vr) printErrors(vr.get());
        return 1;
    }

    FILE* f = nullptr;
    if (fopen_s(&f, argv[3], "wb") != 0 || !f) {
        fprintf(stderr, "cannot write %s\n", argv[3]);
        return 1;
    }
    fwrite(rebuilt->GetBufferPointer(), 1, rebuilt->GetBufferSize(), f);
    fclose(f);
    printf("ok %zu bytes -> %s\n", (size_t)rebuilt->GetBufferSize(), argv[3]);
    return 0;
}
