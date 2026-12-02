//========= Copyright Valve Corporation, All rights reserved. ============//
#include "highres_lightmaps_dx12.h"
#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "staticprop_visibility_dx12.h"
#include "shaderapi/ishaderutil.h"
#include "shaderapi/ipbrmaterialmode_dx12.h"
#include "filesystem.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "zip_utils.h"
#include "hprobe_bsp.h"
#include "cubemap_lump_override.h"
#include "tier0/icommandline.h"
#include "tier0/platform.h"
#include "tier1/lzmaDecoder.h"
#include "tier1/utlbuffer.h"
#include "tier1/strtools.h"
#include "tier2/tier2.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <new>

namespace shaderapidx12
{
namespace
{
using Microsoft::WRL::ComPtr;
const uint32 kNoPage = 0xffffffffu;
// HLSL reports {flag, reason, page+1, cellX, cellY, face+1, UVbits[2], detail}.
constexpr uint32 kFailureWords = 9;
constexpr uint32 kFailureBytes = kFailureWords * sizeof(uint32);
constexpr uint32 kDrawRing = 4096, kDumpDraws = 16, kDumpPairs = 8;
// One highres receiver draw. The failure UAV names a native page and a command-list window, never a draw: these are the candidates.
struct DrawNote { const char *vertexShader, *pixelShader; uint64 fence, meshToken; uint32 page, firstIndex, indexCount; };
// What a minidump of a rejected map needs, as plain data in the breaking frame (the mapped readback memory is not in a dump).
struct FailureDump
{
    uint32 record[kFailureWords]; // {flag, reason, page+1, cellX, cellY, face+1, UVbits[2], detail} exactly as the shader wrote it
    float uv[2];
    uint64 fence, windowAfterFence, mapGeneration;
    uint32 drawCount, pairCount; // draws of the window on the failing page; entries valid in draws[] = min(drawCount, kDumpDraws)
    char message[512];
    struct { char vertexShader[48], pixelShader[48]; uint32 draws; } pairs[kDumpPairs]; // distinct shader pairs of those draws
    struct { char vertexShader[48], pixelShader[48]; uint64 meshToken; uint32 firstIndex, indexCount; } draws[kDumpDraws]; // newest first
};
// The single place a validation report breaks: under a debugger, or with -dx12highresbreak so that the unhandled breakpoint
// reaches the process crash handler and writes a minidump. `dump` holds the decoded record and the failing page's draws
// between the previous clean readback and the failing one; the break stays live through the volatile read. Otherwise the
// report is only logged and highres lighting continues (a release build must not die on a validation report).
__declspec(noinline) void BreakOnHighresFailure(const char *message, const uint32 *record, uint64 fence, uint64 windowAfterFence,
    uint64 mapGeneration, const DrawNote *ring, uint64 ringCount)
{
    FailureDump dump = {};
    memcpy(dump.record, record, sizeof(dump.record)); memcpy(dump.uv, record + 6, sizeof(dump.uv));
    dump.fence = fence; dump.windowAfterFence = windowAfterFence; dump.mapGeneration = mapGeneration;
    V_strncpy(dump.message, message, sizeof(dump.message));
    const char *pairNames[kDumpPairs][2] = {};
    for (uint64 back = 0; back < kDrawRing && back < ringCount; ++back)
    {
        const DrawNote &note = ring[(ringCount - 1 - back) % kDrawRing];
        if (note.fence <= windowAfterFence || note.fence > fence || note.page + 1 != record[2]) continue;
        if (dump.drawCount < kDumpDraws)
        {
            auto &out = dump.draws[dump.drawCount];
            V_strncpy(out.vertexShader, note.vertexShader, sizeof(out.vertexShader)); V_strncpy(out.pixelShader, note.pixelShader, sizeof(out.pixelShader));
            out.meshToken = note.meshToken; out.firstIndex = note.firstIndex; out.indexCount = note.indexCount;
            Warning("Highres candidate draw %llu: fence=%llu page=%u mesh=%llx first=%u count=%u VS=%s PS=%s\n",
                ringCount-back,note.fence,note.page+1,note.meshToken,note.firstIndex,note.indexCount,out.vertexShader,out.pixelShader);
        }
        ++dump.drawCount;
        uint32 pair = 0;
        while (pair < dump.pairCount && (pairNames[pair][0] != note.vertexShader || pairNames[pair][1] != note.pixelShader)) ++pair;
        if (pair == dump.pairCount && pair < kDumpPairs)
        {
            pairNames[pair][0] = note.vertexShader; pairNames[pair][1] = note.pixelShader; ++dump.pairCount;
            V_strncpy(dump.pairs[pair].vertexShader, note.vertexShader, sizeof(dump.pairs[pair].vertexShader));
            V_strncpy(dump.pairs[pair].pixelShader, note.pixelShader, sizeof(dump.pairs[pair].pixelShader));
        }
        if (pair < kDumpPairs) ++dump.pairs[pair].draws;
    }
    const volatile FailureDump *keep = &dump;
    if (Plat_IsInDebugSession() || (CommandLine() && CommandLine()->FindParm("-dx12highresbreak")))
        DebuggerBreak();
    (void)keep->drawCount;
}
struct BspFile
{
    IFileSystem *fs;
    FileHandle_t file = FILESYSTEM_INVALID_HANDLE;
    uint64 bytes = 0;
    BspFile(IFileSystem *f, const char *path) : fs(f)
    {
        if (fs) { file = fs->Open(path, "rb", "GAME"); if (file != FILESYSTEM_INVALID_HANDLE) bytes = fs->Size(file); }
    }
    ~BspFile() { if (file != FILESYSTEM_INVALID_HANDLE) fs->Close(file); }
    static bool Read(void *p, uint32 offset, uint32 count, void *out)
    {
        auto &f = *static_cast<BspFile *>(p);
        if (f.file == FILESYSTEM_INVALID_HANDLE || offset > INT_MAX || count > INT_MAX || uint64(offset)+count > f.bytes) return false;
        f.fs->Seek(f.file, offset, FILESYSTEM_SEEK_HEAD);
        return f.fs->Read(out, count, f.file) == int(count);
    }
};
// The map's enhanced lighting file (maps/<name>.light, a BSP-format container of the rshd manifest and the
// .hlight/.hprobe pak). The map's own lumps reach this renderer only through the native bridge identities.
bool LightPath(const char *map, char path[260])
{
    return hlight::SidecarPath(map, path, 260);
}
bool LightExists(IFileSystem *fs, const char *path)
{
    return fs && fs->FileExists(path, "GAME");
}
// One central-directory entry. Content identity is (method, CRC, sizes); dataOffset is absolute within the BSP and
// follows the engine pack-file and CZipFile rule: local header + central-directory name/extra lengths.
struct PakMember
{
    uint32 method = 0, crc32 = 0, compressedBytes = 0, uncompressedBytes = 0, dataOffset = 0;
    bool found = false;
    bool operator==(const PakMember &o) const
    {
        return found == o.found && method == o.method && crc32 == o.crc32 &&
            compressedBytes == o.compressedBytes && uncompressedBytes == o.uncompressedBytes;
    }
};
// Finds the manifest-named .hlight and its paired .hprobe with one central-directory read; member payloads are not
// touched. Names compare case-insensitively like CZipFile/packfile lookups. A repeated name is an ambiguous pak.
bool LocateAssets(BspFile &bsp, const ShadowMapBspLumpInfo &pak, const char *assetPath, char (&probePath)[260], PakMember (&out)[2])
{
    out[0] = out[1] = {};
    if (!hprobe::ProbeAssetPath(assetPath, probePath, sizeof(probePath))) probePath[0] = 0;
    ZIP_EndOfCentralDirRecord end{}; bool compatible = true;
    if (!hlight::LocatePakDirectory(BspFile::Read, &bsp, pak, end, compatible)) return false;
    std::vector<uint8> directory(end.centralDirectorySize);
    if (!directory.empty() && !BspFile::Read(&bsp, pak.fileofs + end.startOfCentralDirOffset, end.centralDirectorySize, directory.data())) return false;
    const char *const names[2] = { assetPath, probePath };
    const size_t nameBytes[2] = { size_t(V_strlen(assetPath)), size_t(V_strlen(probePath)) };
    size_t cursor = 0;
    for (uint32 i = 0; i < end.nCentralDirectoryEntries_Total; ++i)
    {
        ZIP_FileHeader entry;
        if (sizeof(entry) > directory.size() - cursor) return false;
        memcpy(&entry, directory.data() + cursor, sizeof(entry)); cursor += sizeof(entry);
        if (entry.signature != PKID(1,2) || entry.diskNumberStart) return false;
        const size_t span = size_t(entry.fileNameLength) + (compatible ? size_t(entry.extraFieldLength) + entry.fileCommentLength : 0);
        if (span > directory.size() - cursor) return false;
        const char *name = reinterpret_cast<const char *>(directory.data() + cursor);
        for (uint32 n = 0; n < 2; ++n)
        {
            if (!nameBytes[n] || nameBytes[n] != entry.fileNameLength || V_strnicmp(name, names[n], int(nameBytes[n]))) continue;
            if (out[n].found) return false;
            const uint64 data = uint64(entry.relativeOffsetOfLocalHeader) + sizeof(ZIP_LocalFileHeader) + entry.fileNameLength + entry.extraFieldLength;
            if (data > pak.filelen || entry.compressedSize > pak.filelen - data) return false;
            out[n].method = entry.compressionMethod; out[n].crc32 = entry.crc32;
            out[n].compressedBytes = entry.compressedSize; out[n].uncompressedBytes = entry.uncompressedSize;
            out[n].dataOffset = uint32(pak.fileofs + data); out[n].found = true;
        }
        cursor += span;
    }
    return true;
}
// Reads a stored or Source-LZMA member straight into its exactly sized owned buffer: no pak copy, no second
// full-size decode buffer. new[] alignment satisfies the 4-byte view contracts.
bool ReadPakMember(BspFile &bsp, const PakMember &member, std::unique_ptr<uint8[]> &out)
{
    out.reset();
    if (!member.found || !member.uncompressedBytes || member.uncompressedBytes > hlight::kMaxFileBytes) return false;
    out.reset(new uint8[member.uncompressedBytes]);
    if (member.method == IZip::eCompressionType_None)
        return member.compressedBytes == member.uncompressedBytes && BspFile::Read(&bsp, member.dataOffset, member.compressedBytes, out.get());
    if (member.method != IZip::eCompressionType_LZMA) return false;
    std::unique_ptr<uint8[]> packed(new uint8[member.compressedBytes]);
    if (!BspFile::Read(&bsp, member.dataOffset, member.compressedBytes, packed.get())) return false;
    CLZMAStream stream; stream.InitZIPHeader(member.compressedBytes, member.uncompressedBytes);
    unsigned int consumed = 0, written = 0;
    return stream.Read(packed.get(), member.compressedBytes, out.get(), member.uncompressedBytes, consumed, written) &&
        consumed == member.compressedBytes && written == member.uncompressedBytes;
}
// Immutable once built: the manifest-named .hlight and its optional paired .hprobe, read and validated. Views point
// into the owned buffers; a map adopts a bundle only when its pak members carry the same content identity.
struct MapAssets
{
    PakMember members[2]; // .hlight, .hprobe (found=false when absent)
    std::unique_ptr<uint8[]> hlightBytes, probeBytes;
    hlight::FileView file{};
    hprobe::FileView probeFile{};
    bool valid = false, probeValid = false;
    char error[512] = {}, probeReason[sizeof(DX12HighresMapStatus::probeError)] = {};
    bool Matches(const PakMember (&m)[2]) const { return members[0] == m[0] && members[1] == m[1]; }
};
std::shared_ptr<const MapAssets> BuildAssets(BspFile &bsp, const PakMember (&members)[2], const char *probePath)
{
    auto assets = std::make_shared<MapAssets>();
    assets->members[0] = members[0]; assets->members[1] = members[1];
    if (!ReadPakMember(bsp, members[0], assets->hlightBytes))
    {
        assets->hlightBytes.reset();
        V_strncpy(assets->error, "Highres lightmaps: manifest-named BSP pak asset missing", sizeof(assets->error));
        return assets;
    }
    if (!hlight::ValidateFile(assets->hlightBytes.get(), members[0].uncompressedBytes, assets->file, assets->error, sizeof(assets->error)))
    {
        assets->hlightBytes.reset();
        return assets;
    }
    assets->valid = true;
    if (!*probePath) V_strncpy(assets->probeReason, "the lightmap asset path is not an .hlight", sizeof(assets->probeReason));
    else if (!ReadPakMember(bsp, members[1], assets->probeBytes))
        V_snprintf(assets->probeReason, sizeof(assets->probeReason), "%s is missing from the .light pak; rebake with -restir_shadowmaps", probePath);
    else assets->probeValid = hprobe::ValidateFile(assets->probeBytes.get(), members[1].uncompressedBytes, assets->probeFile, assets->probeReason, sizeof(assets->probeReason)) &&
        hprobe::ValidatePair(assets->probeFile, assets->file, assets->probeReason, sizeof(assets->probeReason));
    if (!assets->probeValid) { assets->probeBytes.reset(); assets->probeFile = {}; }
    return assets;
}
// Worker body: the same reads and validation OnNativeDomain would run, started at the map's first native lump. Any
// non-enhanced, unreadable or already-held map yields nothing; OnNativeDomain then decides synchronously as before.
std::shared_ptr<const MapAssets> PrefetchAssets(IFileSystem *fs, const char *mapPath, std::shared_ptr<const MapAssets> held)
{
    try
    {
        COM_TimestampedLog("Highres lightmaps: asset prefetch - start");
        BspFile bsp(fs, mapPath); ShadowMapBspLumpInfo lumps[HEADER_LUMPS]; uint32 offset, bytes, version, flags; bool compressed;
        if (!ShadowMap_ReadBspDirectory(BspFile::Read, &bsp, lumps, offset, bytes, version, compressed, flags) ||
            version != hlight::kManifestVersion || !bytes || bytes > hlight::kMaxFileBytes) return nullptr;
        std::vector<uint8> manifest(bytes);
        hlight::ManifestView view{}; char error[512];
        if (!BspFile::Read(&bsp, offset, bytes, manifest.data()) ||
            !hlight::ValidateManifest(manifest.data(), bytes, flags, view, error, sizeof(error)) ||
            (!view.mode[SHADOWMAP_MODE_LDR].runtime && !view.mode[SHADOWMAP_MODE_HDR].runtime)) return nullptr;
        const auto &pak = lumps[LUMP_PAKFILE];
        PakMember members[2]; char probePath[260];
        if (pak.uncompressedSize || !pak.filelen || pak.filelen > hlight::kMaxFileBytes ||
            !LocateAssets(bsp, pak, view.header->assetPath, probePath, members) || !members[0].found ||
            (held && held->Matches(members))) return nullptr;
        held.reset();
        auto assets = BuildAssets(bsp, members, probePath);
        COM_TimestampedLog("Highres lightmaps: asset prefetch - end");
        return assets;
    }
    catch (const std::bad_alloc &) { return nullptr; }
}
struct Texture
{
    ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    uint32 width = 0, height = 0, layers = 1;
};
struct NativePage
{
    ShaderAPITextureHandle_t handle = (ShaderAPITextureHandle_t)-1;
    uint64 serial = 0;
    Texture ids, dynamic;
    uint32 nativeWidth = 0, nativeHeight = 0; // Geometry UV domain; independent of cropped companion extents.
    std::vector<uint32> owners;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    DescriptorRangeDX12 table{};
    uint64 tableFence = 0;
    uint32 dirtyHead = kNoPage;
    uint64 retainedFence = 0, constantsFence = 0, constantsView = 0;
    float constantsModel[12] = {};
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = 0;
};
struct DynamicFace
{
    std::vector<float> rgb; // Packed RGB planes, allocated only after an actual nonzero native dynamic contribution.
    uint32 nextDirty = kNoPage;
    bool queued = false;
};
struct ViewStyles { uint64 generation, serial; std::array<float,64> values; };
using DrawConstants = dx12native::DX12HighresDrawConstants;
COMPILE_TIME_ASSERT(sizeof(DrawConstants) == 320);
COMPILE_TIME_ASSERT(hlight::kFaceHasBakedLocalDirect == 16); // highres HLSL owner.z mirror
COMPILE_TIME_ASSERT(hlight::kModelBakedPoseKnown == 1); // owner.w reserves bit 0 for pose
const uint32 kGpuBakedIdentity = 32; // GPU-only face bit: skips three redundant identity matrix loads.
const float kIdentityModel[12] = {1,0,0,0,0,1,0,0,0,0,1,0};
uint32 PowerOfTwoExtent(uint32 used)
{
    uint32 side=1;
    while (side<used) side<<=1;
    return side;
}
uint32 ExtentLog2(uint32 side)
{
    uint32 exponent=0;
    while ((1u<<exponent)<side) ++exponent;
    return exponent;
}
// Positive binary16 and the unsigned 11/10-bit floats share the same exponent bias.
// Round the discarded mantissa bits to nearest-even, carrying through the exponent
// (also correct for subnormals). Saturate rather than producing infinity at the top.
template<unsigned shift> uint32 PackLightComponent(uint16 bits)
{
	const uint32 rounded = (bits + ((1u << (shift - 1)) - 1) + ((bits >> shift) & 1u)) >> shift;
	return std::min(rounded, 0x7bffu >> shift);
}
uint8 PackSunVisibility(uint16 bits)
{
	if (bits >= 0x3c00) return 255;
	const unsigned exponent = bits >> 10;
	if (exponent < 6) return 0; // Below half an R8 step, including all half subnormals.
	const unsigned shift = 25 - exponent;
	return uint8((((1024u + (bits & 1023u)) * 255u) + (1u << (shift - 1))) >> shift);
}
bool SupportsAtlasSampling(ID3D12Device *device, DXGI_FORMAT format)
{
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { format };
	const unsigned required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
	return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
		(support.Support1 & required) == required;
}
void Transition(CCommandRecorderDX12 *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES next)
{
    if (state == next) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = state; barrier.Transition.StateAfter = next;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier); state = next;
}
bool Buffer(ID3D12Device *device, uint64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource> &out)
{
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = heapType;
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = std::max<uint64>(bytes, 256); desc.Height = 1; desc.DepthOrArraySize = 1;
    desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; desc.Flags = flags;
    return SUCCEEDED(CreateCommittedResourceDX12(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out), "highres lightmap", "Highres buffer"));
}
bool MakeTexture(ID3D12Device *device, Texture &out, uint32 width, uint32 height, uint32 layers, DXGI_FORMAT format)
{
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width; desc.Height = height; desc.DepthOrArraySize = UINT16(layers); desc.MipLevels = 1;
    desc.Format = format; desc.SampleDesc.Count = 1;
    if (!layers || layers > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || !width || !height ||
        FAILED(CreateCommittedResourceDX12(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.resource), "highres lightmap", "Highres texture array"))) return false;
    out.width = width; out.height = height; out.layers = layers; return true;
}
bool Heap(ID3D12Device *device, ComPtr<ID3D12DescriptorHeap> &out, uint32 count)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc{}; desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; desc.NumDescriptors = count;
    return SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)));
}
D3D12_CPU_DESCRIPTOR_HANDLE Slot(ID3D12Device *device, ID3D12DescriptorHeap *heap, uint32 index)
{
    auto h = heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(index)*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); return h;
}
void TextureView(ID3D12Device *device, ID3D12Resource *resource, DXGI_FORMAT format, bool array, uint32 layers, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{}; desc.Format = format; desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (array) { desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; desc.Texture2DArray.MipLevels = 1; desc.Texture2DArray.ArraySize = std::max(1u,layers); }
    else { desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; desc.Texture2D.MipLevels = 1; }
    device->CreateShaderResourceView(resource, &desc, dst);
}
void BufferView(ID3D12Device *device, ID3D12Resource *resource, uint32 count, uint32 stride, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{}; desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; desc.Buffer.NumElements = std::max(1u,count); desc.Buffer.StructureByteStride = stride;
    device->CreateShaderResourceView(resource, &desc, dst);
}
// Dense ambient probes: one-mip 3D textures in the order of the t0..t9 space-4 table (R32_UINT indirection,
// R11G11B10_FLOAT DC, six RGBA8_SNORM band textures, R8_UNORM validity, R32_UINT free distance). The format
// literals of hprobe_bsp.h are DXGI_FORMAT values.
COMPILE_TIME_ASSERT(hprobe::kR11G11B10Float == uint32(DXGI_FORMAT_R11G11B10_FLOAT) && hprobe::kRGBA8Snorm == uint32(DXGI_FORMAT_R8G8B8A8_SNORM) &&
    hprobe::kR8Unorm == uint32(DXGI_FORMAT_R8_UNORM) && hprobe::kR32Uint == uint32(DXGI_FORMAT_R32_UINT));
COMPILE_TIME_ASSERT(DX12_PROBE_T_VALIDITY - DX12_PROBE_T_BANDS_FIRST == hprobe::kBands);
const DXGI_FORMAT kProbeFormats[DX12_PROBE_TABLE_COUNT] = { DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R11G11B10_FLOAT,
    DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM,
    DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8_UNORM,
    DXGI_FORMAT_R32_UINT };
const uint32 kProbeTexelBytes[DX12_PROBE_TABLE_COUNT] = { 4, 4, 4, 4, 4, 4, 4, 4, 1, 4 };
// Probe streaming (Impl::StreamProbes): the camera neighbourhood scanned for wanted bricks (24 bricks = 2304 units at
// spacing 24), the bricks uploaded per submission (about 1 MiB of staging over the nine atlas tables) and the smallest
// useful atlas.
const int32 kProbeStreamRadiusBricks = 24;
const size_t kProbeStreamBricksPerSubmission = 256;
const uint32 kProbeStreamMinBricks = 512;
struct Texture3D
{
    ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    uint32 width = 0, height = 0, depth = 0;
};
D3D12_RESOURCE_DESC Texture3DDesc(uint32 width, uint32 height, uint32 depth, DXGI_FORMAT format)
{
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Width = width; desc.Height = height; desc.DepthOrArraySize = UINT16(depth); desc.MipLevels = 1;
    desc.Format = format; desc.SampleDesc.Count = 1;
    return desc;
}
bool MakeTexture3D(ID3D12Device *device, Texture3D &out, uint32 width, uint32 height, uint32 depth, DXGI_FORMAT format)
{
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const D3D12_RESOURCE_DESC desc = Texture3DDesc(width, height, depth, format);
    if (FAILED(CreateCommittedResourceDX12(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.resource), "probe grid", "Probe volume"))) return false;
    out.width = width; out.height = height; out.depth = depth; return true;
}
// resource == nullptr creates the typed null view the fallback table binds.
void Texture3DView(ID3D12Device *device, ID3D12Resource *resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{}; desc.Format = format; desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; desc.Texture3D.MipLevels = 1;
    device->CreateShaderResourceView(resource, &desc, dst);
}
uint64 CommittedBytes(ID3D12Device *device, ID3D12Resource *resource)
{
    if (!resource) return 0;
    const auto desc = resource->GetDesc();
    return device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
}
}
// Guards the native-domain state. Unlocking publishes the two flags every draw reads (EnhancedMap, Rejected), so the
// recording thread tests them without taking the lock.
struct HighresStateMutex
{
    std::recursive_mutex inner;
    const bool &enhanced;
    const DX12HighresMapStatus &status;
    std::atomic<bool> enhancedPublished{false}, rejectedPublished{false};
    std::atomic<uint64> statePublished{0}; // nativeMapGeneration << 2 | state, one word so a reader never sees a torn pair
    HighresStateMutex(const bool &enhancedRequired, const DX12HighresMapStatus &mapStatus) : enhanced(enhancedRequired), status(mapStatus) {}
};
struct HighresStateLock
{
    HighresStateMutex &mutex;
    explicit HighresStateLock(HighresStateMutex &m) : mutex(m) { mutex.inner.lock(); }
    ~HighresStateLock()
    {
        mutex.enhancedPublished.store(mutex.enhanced, std::memory_order_relaxed);
        mutex.rejectedPublished.store(mutex.status.state == DX12_HIGHRES_REJECTED, std::memory_order_relaxed);
        mutex.statePublished.store((mutex.status.nativeMapGeneration << 2) | uint64(mutex.status.state), std::memory_order_relaxed);
        mutex.inner.unlock();
    }
    HighresStateLock(const HighresStateLock &) = delete;
    HighresStateLock &operator=(const HighresStateLock &) = delete;
};
struct CHighresLightmapsDX12::Impl
{
    HighresStateMutex mutex{ enhancedRequired, status };
    CShaderDeviceDX12 *device = nullptr;
    CShaderAPIDX12 *api = nullptr;
    DX12HighresMapStatus status{};
    char error[512] = {}, mapPath[260] = {};
    std::shared_ptr<const HlightNativeDomain> domain;
    std::shared_ptr<const HlightNativeAtlas> atlas;
    // Validated pak assets of the admitted (or last admitted) map; retained across retire so a reload of identical pak
    // content skips the decode. prefetch writes prefetched; both are touched by this thread only after JoinPrefetch.
    std::shared_ptr<const MapAssets> assets, prefetched;
    std::thread prefetch;
    void JoinPrefetch() { if (prefetch.joinable()) prefetch.join(); }
    hlight::FileView file{};
    const hlight::ModeView *mode = nullptr;
    bool enhancedRequired = false;
    bool bridgeAttempted = false;
    bool receiverSnapshots = false; // receiver state the precached materials were last refreshed under
    std::vector<DynamicFace> dynamics;
    std::vector<NativePage> pages;
    NativePage neutral; // Explicit native white/unlit standard textures; never a fabricated face.
    struct SpecialPage { ShaderAPITextureHandle_t handle = 0; uint64 serial = 0; };
    SpecialPage specialPages[2];
    std::vector<HlightFaceGpuDX12> faces;
    std::vector<HlightTileGpuDX12> tiles;
    Texture groups[4];
    Texture sunGroups[4];
    uint32 separateSunRoute = 0;
    DXGI_FORMAT groupFormats[4] = {};
    Texture zeroDynamic; // Shared 1x1 exact zero; native pages materialize a companion only when needed.
    std::vector<uint32> pageGroup, pageSlice;
    ComPtr<ID3D12Resource> faceBuffer, tileBuffer, failureBuffer;
    D3D12_RESOURCE_STATES faceState = D3D12_RESOURCE_STATE_COPY_DEST, tileState = D3D12_RESOURCE_STATE_COPY_DEST;
    std::vector<std::array<uint32,4>> visibilityFaces, visibilityMeshes;
    ComPtr<ID3D12Resource> visibilityBuffers[4];
    D3D12_RESOURCE_STATES visibilityStates[4] = {D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_DEST};
    ComPtr<ID3D12DescriptorHeap> visibilityDescriptors;
    uint64 visibilityRetainedFence = 0;
    D3D12_RESOURCE_STATES failureState = D3D12_RESOURCE_STATE_COPY_DEST;
    bool metadataUploaded = false, failureUsed = false;
    struct Readback { uint64 fence, generation, sourceAddress; ComPtr<ID3D12Resource> resource; };
    std::vector<Readback> readbacks;
    ComPtr<ID3D12Resource> spareReadback;
    std::vector<uint8> scratch;
    std::vector<ViewStyles> views;
    uint64 nextViewSerial = 1, commonRetainedFence = 0, polledFence = ~uint64(0);
    // The current load's .light lump patch (SidecarLumpPatch), read once per map name.
    char patchMap[260] = {};
    bool patchValid = false;
    HlightSidecarPatch patch;
    // Dense ambient probes (maps/<name>.hprobe beside the .hlight in the pak): the selected mode's CPU asset lives with the
    // map; the nine textures become resident on the first PBR probe consumer draw and are dropped with the device.
    hprobe::FileView probeFile{};
    const hprobe::ModeView *probeMode = nullptr;
    Texture3D probeTextures[DX12_PROBE_TABLE_COUNT];
    ComPtr<ID3D12DescriptorHeap> probeViews, probeNullViews;
    bool probeResident = false;
    DescriptorRangeDX12 probeTable{};
    uint64 probeTableFence = 0, probeRetainedFence = 0, probeConstantsFence = 0;
    D3D12_GPU_VIRTUAL_ADDRESS probeConstantsAddress = 0;
    // Atlas bricks of the GPU textures: the asset's layout, or the capacity-limited streaming atlas.
    uint32 probeGpuAtlas[3] = {};
    // Streaming (the whole grid does not fit the adapter budget): the indirection keeps the full brick extent and maps each
    // brick to its GPU atlas slot or hlight::kMissing (Probe_Decode then uses the engine ambient cube). Each submission
    // uploads a bounded number of the bricks nearest the camera into slots whose bricks are no longer wanted.
    bool probeStreaming = false;
    std::vector<uint32> probeCellOf;    // asset slot -> indirection cell
    std::vector<uint32> probeGpuSlotOf; // asset slot -> GPU slot or kMissing
    std::vector<uint32> probeDiskOf;    // GPU slot -> asset slot or kMissing
    std::vector<uint32> probeWanted;    // asset slot -> epoch of the last wanted set that contained it
    std::vector<std::pair<uint32,uint32>> probeOrder; // wanted set: (squared brick distance, asset slot), nearest first
    std::vector<std::pair<uint32,uint32>> probeMoves, probeCellUpdates;
    std::vector<uint8> probeStaging;
    uint32 probeEpoch = 0, probeOrderNext = 0, probeEvictCursor = 0;
    int32 probeCameraBrick[3] = {INT_MIN, INT_MIN, INT_MIN};
    uint64 probeStreamFence = 0;
    // Recent highres receiver draws, oldest overwritten first; a rejection is attributed to those of its window (BreakOnHighresFailure).
    std::array<DrawNote,kDrawRing> draws = {};
    uint64 drawCount = 0, cleanFence = 0; // cleanFence: the newest readback that carried no failure
    bool failureLogged = false; // the shader latches its first failure, so each map reports once
    void NoteDraw(const DrawIdentity &draw, uint64 fence, uint32 page)
    {
        draws[drawCount++ % kDrawRing] = {draw.vertexShader, draw.pixelShader, fence, draw.meshToken, page, draw.firstIndex, draw.indexCount};
    }
    // Anything wrong with the .light or a runtime step only drops the enhanced lighting: the map keeps its native lighting.
    void Fail(const char *reason)
    {
        // A map already on its own lighting (no enhanced asset) has nothing left to drop.
        if (status.state == DX12_HIGHRES_REJECTED || (status.state == DX12_HIGHRES_ORDINARY && !enhancedRequired && !mode)) return;
        Disable(reason && *reason ? reason : "Highres lightmaps: native boundary failed");
    }
    // The native engine bridge broke its contract: nothing of this map can be drawn safely.
    void Reject(const char *reason)
    {
        if (status.state != DX12_HIGHRES_REJECTED)
        {
            V_strncpy(error, reason && *reason ? reason : "Highres lightmaps: native boundary failed", sizeof(error));
            Warning("Highres lightmaps: map rejected before client disconnect: %s\n", error);
        }
        status.state = DX12_HIGHRES_REJECTED;
    }
    void Disable(const char *reason)
    {
        if (reason != error) V_strncpy(error, reason && *reason ? reason : "Highres lightmaps: enhanced sidecar is incompatible with native materials", sizeof(error));
        Warning("Highres lightmaps: enhanced lighting disabled; continuing with the map's own lighting: %s\n", error);
        ClearGpu();
        ClearProbes();
        atlas.reset();
        dynamics.clear();
        mode = nullptr;
        enhancedRequired = false;
        status.state = DX12_HIGHRES_ORDINARY;
        status.layoutGeneration = 0;
        status.pageCount = 0;
    }
    void Detach()
    {
        if (!api) return;
        for (auto &page : pages)
        {
            auto *texture = api->FindTexture(page.handle);
            if (texture && texture->allocationSerial == page.serial) { texture->highresPage = kNoPage; texture->highresLayoutGeneration = 0; }
        }
    }
    void ClearGpu()
    {
        Detach(); pages.clear(); faces.clear(); tiles.clear();
        neutral={}; zeroDynamic={};
        for (auto &special : specialPages) special = {};
        for (auto &dynamic : dynamics) { dynamic.queued = false; dynamic.nextDirty = kNoPage; }
        for (auto &group : groups) group = {};
        for (auto &group : sunGroups) group = {};
        separateSunRoute = 0;
        faceBuffer.Reset(); tileBuffer.Reset(); failureBuffer.Reset();
        spareReadback.Reset();
        visibilityFaces.clear(); visibilityMeshes.clear(); visibilityDescriptors.Reset(); visibilityRetainedFence=0;
        for (uint32 i=0;i<4;++i) { visibilityBuffers[i].Reset(); visibilityStates[i]=D3D12_RESOURCE_STATE_COPY_DEST; }
        metadataUploaded = failureUsed = failureLogged = false;
        commonRetainedFence = 0;
        faceState = tileState = failureState = D3D12_RESOURCE_STATE_COPY_DEST;
        status.gpuBytes = 0;
    }
    void ClearProbeGpu()
    {
        for (auto &texture : probeTextures) texture = {};
        probeViews.Reset(); probeNullViews.Reset(); probeResident = false;
        probeTable = {}; probeTableFence = probeRetainedFence = probeConstantsFence = 0; probeConstantsAddress = 0;
        probeStreaming = false;
        probeCellOf.clear(); probeGpuSlotOf.clear(); probeDiskOf.clear(); probeWanted.clear(); probeOrder.clear();
        probeEpoch = probeOrderNext = probeEvictCursor = 0; probeStreamFence = 0;
        probeCameraBrick[0] = probeCameraBrick[1] = probeCameraBrick[2] = INT_MIN;
        status.probeBytes = 0;
        if (probeMode) status.probeError[0] = 0; // a validated asset's only runtime failure is residency, retried on the next device
    }
    void ClearProbes() { ClearProbeGpu(); probeMode = nullptr; probeFile = {}; }
    void Poll()
    {
        if (!device) return;
        const uint64 completed = device->CompletedFenceValue();
        if (completed == polledFence) return;
        polledFence = completed;
        for (size_t i=0; i<readbacks.size();)
        {
            auto &r = readbacks[i]; if (r.fence > completed) { ++i; continue; }
            uint32 *value = nullptr; D3D12_RANGE read{0,kFailureBytes};
            if (FAILED(r.resource->Map(0,&read,reinterpret_cast<void **>(&value)))) Fail("Highres lightmaps: GPU validation readback failed");
            else
            {
                if (value[0] && domain && r.generation == domain->mapGeneration)
                {
                    if (!failureLogged)
                    {
                        failureLogged = true;
                        const char *reasons[] = {"unknown", "coordinate bounds", "owner ID", "tile index", "tile page group", "lightstyle"};
                        float uv[2]; memcpy(uv,value+6,sizeof(uv));
                        char reason[512];
                        V_snprintf(reason,sizeof(reason),
                            "Highres lightmaps: shader sampled an unowned native lightmap cell "
                            "(reason=%s page=%u cell=%d,%d face=%u UV=%.9g,%.9g detail=%u); highres lighting continues",
                            value[1]<ARRAYSIZE(reasons)?reasons[value[1]]:reasons[0],value[2],
                            static_cast<int32>(value[3]),static_cast<int32>(value[4]),value[5],uv[0],uv[1],value[8]);
                        Warning("%s\n",reason);
                        BreakOnHighresFailure(reason,value,r.fence,cleanFence,r.generation,draws.data(),drawCount);
                    }
                }
                else if (!value[0]) cleanFence = r.fence;
                D3D12_RANGE written{0,0}; r.resource->Unmap(0,&written);
                // Recycle only after both the copy fence and the CPU validation
                // read are complete. Other in-flight generations remain distinct.
                if (!spareReadback) spareReadback=std::move(r.resource);
            }
            readbacks.erase(readbacks.begin()+i);
        }
    }
    bool CopyFailure()
    {
        if (!failureUsed || !failureBuffer || !device->CommandList()) return true;
        const uint64 fence = device->NextFenceValue();
        Readback r{}; r.fence = fence; r.generation = domain->mapGeneration;
        r.sourceAddress = failureBuffer->GetGPUVirtualAddress();
        const bool reuse = !readbacks.empty() && readbacks.back().fence == fence &&
            readbacks.back().generation == r.generation && readbacks.back().sourceAddress == r.sourceAddress;
        if (reuse) r.resource = readbacks.back().resource;
        else if (spareReadback) r.resource=std::move(spareReadback);
        else if (!Buffer(device->NativeDevice(),256,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST,r.resource)) return false;
        api->m_Pipeline.RetainExternalResource(r.resource.Get(), fence);
        api->m_Pipeline.RetainExternalResource(failureBuffer.Get(),fence);
        Transition(device->CommandList(),failureBuffer.Get(),failureState,D3D12_RESOURCE_STATE_COPY_SOURCE);
        device->CommandList()->CopyBufferRegion(r.resource.Get(),0,failureBuffer.Get(),0,kFailureBytes);
        Transition(device->CommandList(),failureBuffer.Get(),failureState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!reuse)
        {
            try { readbacks.push_back(std::move(r)); }
            catch (const std::bad_alloc &) { return false; }
        }
        failureUsed = false; return true;
    }
    // Small row chunks avoid a second whole-atlas allocation. UploadStructured provides
    // fence-owned upload storage; the native texture and its old contents remain owned.
    bool Upload(Texture &texture, uint32 slice, uint32 x, uint32 y, uint32 width, uint32 height,
        DXGI_FORMAT format, uint32 pixelBytes, const uint8 *source, size_t sourcePitch, bool splitRGBA16 = false)
    {
        const uint32 pitch = (width*pixelBytes+255u)&~255u;
        const uint64 fence = device->NextFenceValue();
        auto *list = device->CommandList(); if (!list) return false;
        api->m_Pipeline.RetainExternalResource(texture.resource.Get(),fence);
        Transition(list,texture.resource.Get(),texture.state,D3D12_RESOURCE_STATE_COPY_DEST);
        for (uint32 row=0; row<height; row+=128)
        {
            const uint32 rows = std::min(128u,height-row); const size_t bytes = (size_t(pitch)*rows+511)&~size_t(511);
            if (bytes > scratch.size()) return false;
            if (!source) memset(scratch.data(),0,bytes);
            else for (uint32 r=0;r<rows;++r)
            {
                uint8 *dst = scratch.data() + size_t(r)*pitch;
                const uint8 *src = source + size_t(row+r)*sourcePitch;
                const uint16 *rgba = reinterpret_cast<const uint16 *>(src);
                if (!splitRGBA16) memcpy(dst,src,size_t(width)*pixelBytes);
                else if (format == DXGI_FORMAT_R8_UNORM)
                {
                    for (uint32 i=0;i<width;++i,rgba+=4) dst[i] = PackSunVisibility(rgba[3]);
                }
                else
                {
                    uint32 *rgb = reinterpret_cast<uint32 *>(dst);
                    for (uint32 i=0;i<width;++i,rgba+=4)
                        rgb[i] = PackLightComponent<4>(rgba[0]) | (PackLightComponent<4>(rgba[1]) << 11) | (PackLightComponent<5>(rgba[2]) << 22);
                }
            }
            ID3D12Resource *upload = nullptr; uint64 offset = 0;
            if (!api->m_Pipeline.UploadStructured(scratch.data(),bytes,512,fence,&upload,&offset)) return false;
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{}; src.pResource = upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset; src.PlacedFootprint.Footprint = {format,width,rows,1,pitch};
            dst.pResource = texture.resource.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = slice;
            list->CopyTextureRegion(&dst,x,y+row,0,&src,nullptr);
        }
        return true;
    }
    bool UploadBuffer(ID3D12Resource *buffer, D3D12_RESOURCE_STATES &state, const void *data, size_t bytes,
        size_t destinationOffset=0, bool finalize=true)
    {
        if (!bytes) return true;
        const uint64 fence = device->NextFenceValue();
        api->m_Pipeline.RetainExternalResource(buffer,fence);
        Transition(device->CommandList(),buffer,state,D3D12_RESOURCE_STATE_COPY_DEST);
        // Keep dense map payloads out of a single oversized transient upload allocation.
        for (size_t copied=0;copied<bytes;)
        {
            const size_t chunk=std::min<size_t>(bytes-copied,8u*1024u*1024u);
            ID3D12Resource *upload=nullptr; uint64 offset=0;
            if (!api->m_Pipeline.UploadStructured(static_cast<const uint8 *>(data)+copied,chunk,1,fence,&upload,&offset)) return false;
            device->CommandList()->CopyBufferRegion(buffer,destinationOffset+copied,upload,offset,chunk);
            copied+=chunk;
        }
        if (finalize) Transition(device->CommandList(),buffer,state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return true;
    }
    // Probe volumes are read by pixel shaders (models) and vertex shaders (per-sprite detail gather).
    static constexpr D3D12_RESOURCE_STATES kProbeReadState =
        D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // One-mip 3D upload in slice groups of at most 8 MiB: rows are padded to the 256-byte pitch, a slice is pitch * height.
    bool Upload3D(Texture3D &texture, DXGI_FORMAT format, uint32 pixelBytes, const uint8 *source)
    {
        auto *list = device->CommandList(); const uint64 fence = device->NextFenceValue();
        const uint32 pitch = (texture.width*pixelBytes+255u)&~255u;
        const size_t slice = size_t(pitch)*texture.height;
        const uint32 group = uint32(std::max<size_t>(1, (size_t(8) << 20)/slice));
        api->m_Pipeline.RetainExternalResource(texture.resource.Get(),fence);
        Transition(list,texture.resource.Get(),texture.state,D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<uint8> staging((slice*std::min(group,texture.depth)+511)&~size_t(511));
        for (uint32 z=0; z<texture.depth; z+=group)
        {
            const uint32 slices = std::min(group,texture.depth-z); const size_t bytes = (slice*slices+511)&~size_t(511);
            memset(staging.data(),0,bytes);
            for (uint32 d=0; d<slices; ++d) for (uint32 y=0; y<texture.height; ++y)
                memcpy(staging.data()+d*slice+size_t(y)*pitch,source+(size_t(z+d)*texture.height+y)*texture.width*pixelBytes,size_t(texture.width)*pixelBytes);
            ID3D12Resource *upload = nullptr; uint64 offset = 0;
            if (!api->m_Pipeline.UploadStructured(staging.data(),bytes,512,fence,&upload,&offset)) return false;
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{}; src.pResource = upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset; src.PlacedFootprint.Footprint = {format,texture.width,texture.height,slices,pitch};
            dst.pResource = texture.resource.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
            list->CopyTextureRegion(&dst,0,0,z,&src,nullptr);
        }
        Transition(list,texture.resource.Get(),texture.state,kProbeReadState);
        return true;
    }
    // Selects the optional probe grid paired with the admitted .hlight for the selected mode. Failure only records the
    // reason in the status: PBR model receivers then bind the engine ambient cube and nothing else changes.
    void SelectProbes()
    {
        if (assets->probeValid)
        {
            probeFile = assets->probeFile;
            if ((probeMode = hprobe::FindMode(probeFile,domain->faceLump,domain->lightingLump))) { status.probeBrickCount=probeMode->record->brickCount; return; }
            probeFile = {};
        }
        V_strncpy(status.probeError,assets->probeValid?"the asset has no grid for the selected lighting mode":assets->probeReason,sizeof(status.probeError));
    }
    // The asset arrays of each probe texture in DX12_PROBE_T_* order (indirection, DC, six bands, validity, free distance).
    void ProbeSources(const uint8 *(&sources)[DX12_PROBE_TABLE_COUNT]) const
    {
        const uint64 texels = hprobe::AtlasTexels(*probeMode->grid);
        sources[DX12_PROBE_T_INDIRECTION] = reinterpret_cast<const uint8 *>(probeMode->indirection);
        sources[DX12_PROBE_T_DC] = reinterpret_cast<const uint8 *>(probeMode->dc);
        for (uint32 b=0; b<hprobe::kBands; ++b) sources[DX12_PROBE_T_BANDS_FIRST+b] = reinterpret_cast<const uint8 *>(probeMode->bands)+uint64(b)*texels*4;
        sources[DX12_PROBE_T_VALIDITY] = probeMode->validity;
        sources[DX12_PROBE_T_FREE_DISTANCE] = reinterpret_cast<const uint8 *>(probeMode->freeDistance);
    }
    // Upload small grids whole. Large grids stream through a bounded camera-local atlas. On small adapters the
    // first probe draw precedes creation of several view targets, so today's free space is not all available.
    // A failure latches the reason (cleared with the device) and leaves every probe draw on the fallback table.
    bool MakeProbesResident()
    {
        const hprobe::GridDisk &g = *probeMode->grid; ID3D12Device *d3d = device->NativeDevice();
        const auto textureBytes = [&](uint32 i, const uint32 atlas[3])
        {
            // The indirection has the brick extent; every other texture is the padded 5x5x5-per-brick atlas.
            const bool indirection = i == DX12_PROBE_T_INDIRECTION;
            uint32 e[3]; for (uint32 axis=0; axis<3; ++axis) e[axis] = indirection ? g.brickDims[axis] : atlas[axis]*hprobe::kBrickProbes;
            const D3D12_RESOURCE_DESC desc = Texture3DDesc(e[0],e[1],e[2],kProbeFormats[i]);
            return uint64(d3d->GetResourceAllocationInfo(0,1,&desc).SizeInBytes);
        };
        const auto gridBytes = [&](const uint32 atlas[3]) { uint64 sum = 0; for (uint32 i=0; i<DX12_PROBE_TABLE_COUNT; ++i) sum += textureBytes(i,atlas); return sum; };
        uint32 atlasBricks[3] = {g.atlasBricks[0], g.atlasBricks[1], g.atlasBricks[2]};
        const uint64 required = gridBytes(atlasBricks);
        uint64_t usage = 0, budget = 0;
        const bool known = device->QueryLocalVideoMemory(usage,budget);
        uint32 capacity = g.brickCount;
        char failureText[192] = {}; const char *failure = nullptr;
        const uint64 smallBudget = uint64(2) << 30;
        const uint64 lateViewBytes = uint64(288) << 20; // 260-272 MiB after probe admission on the 1080p low tier.
        const uint64 target = budget/8*7;
        const uint64 headroom = target > usage ? target-usage : 0;
        const bool fitSmallAdapter = known && budget <= smallBudget && device->PerformanceTier() == SHADERAPIDX12_ADAPTER_TIER_LOW &&
            !(CommandLine() && (CommandLine()->CheckParm("-dx12novramfit") || CommandLine()->CheckParm("-dx12vramfullprobes")));
        const uint64 available = fitSmallAdapter ? (headroom > lateViewBytes ? headroom-lateViewBytes : 0) :
            std::max(uint64(32) << 20, headroom);
        if (known && ((fitSmallAdapter && required > available) || usage+required > budget/4*3))
        {
            const uint64 pool = std::min(uint64(256) << 20, available);
            capacity = uint32(std::min<uint64>(g.brickCount, pool/(uint64(hprobe::kBrickProbes*hprobe::kBrickProbes*hprobe::kBrickProbes)*hprobe::kBytesPerProbe)));
            for (;;)
            {
                if (capacity) hprobe::AtlasBricks(capacity,atlasBricks);
                if (!capacity || gridBytes(atlasBricks) <= pool) break;
                capacity = capacity/10*9;
            }
            if (capacity < kProbeStreamMinBricks)
            {
                V_snprintf(failureText,sizeof(failureText),"%.0f MiB grid does not fit the adapter budget and its %.0f MiB indirection leaves no streaming pool (%.0f of %.0f MiB in use)",
                    required/1048576.0,textureBytes(DX12_PROBE_T_INDIRECTION,atlasBricks)/1048576.0,
                    usage/1048576.0,budget/1048576.0);
                failure = failureText;
            }
            probeStreaming = true;
        }
        if (!failure && !Heap(d3d,probeViews,DX12_PROBE_TABLE_COUNT)) failure = "descriptor allocation failed";
        for (uint32 i=0; !failure && i<DX12_PROBE_TABLE_COUNT; ++i)
        {
            const bool indirection = i == DX12_PROBE_T_INDIRECTION;
            uint32 e[3];
            for (uint32 axis=0; axis<3; ++axis)
                e[axis] = indirection ? g.brickDims[axis] : atlasBricks[axis]*hprobe::kBrickProbes;
            if (!MakeTexture3D(d3d,probeTextures[i],e[0],e[1],e[2],kProbeFormats[i])) failure = "texture allocation failed";
            else Texture3DView(d3d,probeTextures[i].resource.Get(),kProbeFormats[i],Slot(d3d,probeViews.Get(),i));
        }
        const uint8 *sources[DX12_PROBE_TABLE_COUNT]; ProbeSources(sources);
        if (!failure && !probeStreaming)
        {
            for (uint32 i=0; !failure && i<DX12_PROBE_TABLE_COUNT; ++i)
                if (!Upload3D(probeTextures[i],kProbeFormats[i],kProbeTexelBytes[i],sources[i])) failure = "upload failed";
        }
        else if (!failure)
        {
            // Every brick starts unloaded; the atlas textures are filled slot by slot.
            const uint64 cells = uint64(g.brickDims[0])*g.brickDims[1]*g.brickDims[2];
            const std::vector<uint32> missing(size_t(cells), hlight::kMissing);
            if (!Upload3D(probeTextures[DX12_PROBE_T_INDIRECTION],kProbeFormats[DX12_PROBE_T_INDIRECTION],4,reinterpret_cast<const uint8 *>(missing.data())))
                failure = "upload failed";
            auto *list = device->CommandList();
            for (uint32 i=0; !failure && i<DX12_PROBE_TABLE_COUNT; ++i)
                if (i != DX12_PROBE_T_INDIRECTION) Transition(list,probeTextures[i].resource.Get(),probeTextures[i].state,kProbeReadState);
            probeCellOf.assign(g.brickCount,hlight::kMissing);
            for (uint64 cell=0; cell<cells; ++cell)
                if (probeMode->indirection[cell] != hlight::kMissing) probeCellOf[probeMode->indirection[cell]] = uint32(cell);
            probeGpuSlotOf.assign(g.brickCount,hlight::kMissing);
            probeDiskOf.assign(capacity,hlight::kMissing);
            probeWanted.assign(g.brickCount,0);
        }
        if (failure)
        {
            ClearProbeGpu(); V_snprintf(status.probeError,sizeof(status.probeError),"GPU residency: %s",failure);
            Warning("Highres lightmaps: ambient probe grid unavailable (%s); PBR models use the engine ambient cube\n",status.probeError);
            return false;
        }
        memcpy(probeGpuAtlas,atlasBricks,sizeof(probeGpuAtlas));
        for (const auto &texture : probeTextures) status.probeBytes += CommittedBytes(d3d,texture.resource.Get());
        if (probeStreaming)
            Msg("Highres lightmaps: ambient probe grid streams %u of %u bricks near the camera (%.0f MiB resident; the whole grid needs %.0f MiB, %.0f of %.0f MiB in use)\n",
                capacity,g.brickCount,status.probeBytes/1048576.0,required/1048576.0,usage/1048576.0,budget/1048576.0);
        probeResident = true; return true;
    }
    // Streaming residency, once per submission on the first probe consumer draw: when the camera enters another brick the
    // wanted set becomes the valid bricks within kProbeStreamRadiusBricks, nearest first, up to the atlas capacity; then up
    // to kProbeStreamBricksPerSubmission missing wanted bricks are copied into slots whose bricks are no longer wanted and
    // the indirection cells of both bricks are rewritten. The copies precede every probe draw of the submission, and the
    // queue orders them after the draws of earlier submissions that sampled the evicted slots.
    void StreamProbes(uint64 fence)
    {
        if (probeStreamFence == fence) return;
        probeStreamFence = fence;
        const hprobe::GridDisk &g = *probeMode->grid;
        float eye[3]; api->GetWorldSpaceCameraPosition(eye);
        const float brickSize = g.spacing*float(hprobe::kBrickCells);
        int32 camera[3];
        for (uint32 axis=0; axis<3; ++axis) camera[axis] = int32(floorf((eye[axis]-g.origin[axis])/brickSize));
        if (memcmp(camera,probeCameraBrick,sizeof(camera)))
        {
            memcpy(probeCameraBrick,camera,sizeof(camera));
            probeOrder.clear(); probeOrderNext = 0; ++probeEpoch;
            int32 lo[3], hi[3];
            for (uint32 axis=0; axis<3; ++axis)
            {
                lo[axis] = std::max(0, camera[axis]-kProbeStreamRadiusBricks);
                hi[axis] = std::min(int32(g.brickDims[axis])-1, camera[axis]+kProbeStreamRadiusBricks);
            }
            for (int32 z=lo[2]; z<=hi[2]; ++z) for (int32 y=lo[1]; y<=hi[1]; ++y) for (int32 x=lo[0]; x<=hi[0]; ++x)
            {
                const uint32 slot = probeMode->indirection[uint64(x)+uint64(g.brickDims[0])*(uint64(y)+uint64(g.brickDims[1])*uint64(z))];
                if (slot == hlight::kMissing) continue;
                const int32 dx = x-camera[0], dy = y-camera[1], dz = z-camera[2];
                probeOrder.emplace_back(uint32(dx*dx+dy*dy+dz*dz),slot);
            }
            if (probeOrder.size() > probeDiskOf.size())
            {
                std::nth_element(probeOrder.begin(),probeOrder.begin()+probeDiskOf.size(),probeOrder.end());
                probeOrder.resize(probeDiskOf.size());
            }
            std::sort(probeOrder.begin(),probeOrder.end());
            for (const auto &wanted : probeOrder) probeWanted[wanted.second] = probeEpoch;
        }
        probeMoves.clear(); probeCellUpdates.clear();
        while (probeOrderNext < probeOrder.size() && probeMoves.size() < kProbeStreamBricksPerSubmission)
        {
            const uint32 disk = probeOrder[probeOrderNext++].second;
            if (probeGpuSlotOf[disk] != hlight::kMissing) continue;
            // The wanted set never exceeds the capacity, so a slot holding an unwanted (or no) brick always exists.
            uint32 gpu = hlight::kMissing;
            for (size_t n=0; n<probeDiskOf.size() && gpu==hlight::kMissing; ++n)
            {
                const uint32 candidate = probeEvictCursor; probeEvictCursor = uint32((probeEvictCursor+1)%probeDiskOf.size());
                const uint32 owner = probeDiskOf[candidate];
                if (owner == hlight::kMissing || probeWanted[owner] != probeEpoch) gpu = candidate;
            }
            if (gpu == hlight::kMissing) break;
            const uint32 old = probeDiskOf[gpu];
            if (old != hlight::kMissing) { probeGpuSlotOf[old] = hlight::kMissing; probeCellUpdates.emplace_back(probeCellOf[old],hlight::kMissing); }
            probeDiskOf[gpu] = disk; probeGpuSlotOf[disk] = gpu;
            probeCellUpdates.emplace_back(probeCellOf[disk],gpu);
            probeMoves.emplace_back(disk,gpu);
        }
        if (probeMoves.empty()) return;

        auto *list = device->CommandList();
        for (auto &texture : probeTextures)
        {
            api->m_Pipeline.RetainExternalResource(texture.resource.Get(),fence);
            Transition(list,texture.resource.Get(),texture.state,D3D12_RESOURCE_STATE_COPY_DEST);
        }
        const uint8 *sources[DX12_PROBE_TABLE_COUNT]; ProbeSources(sources);
        // Each table's moved bricks sit side by side in one placed footprint (width 5 per brick, at most 1280 texels) and
        // each copy selects its brick with a source box; the cell updates likewise form one row. UploadStructured takes
        // whole multiples of its stride, so the staging is padded to the placement alignment.
        constexpr uint32 kSide = hprobe::kBrickProbes;
        const auto pitch = [](size_t bytes) { return uint32((bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT-1) & ~size_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT-1)); };
        const auto placed = [](size_t bytes) { return (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT-1) & ~size_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT-1); };
        const uint32 width = uint32(probeMoves.size())*kSide;
        bool ok = true;
        for (uint32 i=0; ok && i<DX12_PROBE_TABLE_COUNT; ++i)
        {
            if (i == DX12_PROBE_T_INDIRECTION) continue;
            const uint32 bytes = kProbeTexelBytes[i], rowPitch = pitch(size_t(width)*bytes);
            probeStaging.assign(placed(size_t(rowPitch)*kSide*kSide),0);
            const size_t atlasPitch = size_t(g.atlasBricks[0])*kSide*bytes;
            const size_t atlasSlice = atlasPitch*g.atlasBricks[1]*kSide;
            for (size_t k=0; k<probeMoves.size(); ++k)
            {
                const uint8 *brick = sources[i]+size_t(hprobe::TexelIndex(g,probeMoves[k].first,0,0,0))*bytes;
                for (uint32 z=0; z<kSide; ++z) for (uint32 y=0; y<kSide; ++y)
                    memcpy(probeStaging.data()+(size_t(z)*kSide+y)*rowPitch+k*kSide*bytes,
                        brick+z*atlasSlice+y*atlasPitch,kSide*bytes);
            }
            ID3D12Resource *upload = nullptr; uint64 offset = 0;
            if (!api->m_Pipeline.UploadStructured(probeStaging.data(),probeStaging.size(),D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,fence,&upload,&offset)) { ok = false; break; }
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset; src.PlacedFootprint.Footprint = {kProbeFormats[i],width,kSide,kSide,rowPitch};
            dst.pResource = probeTextures[i].resource.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
            for (size_t k=0; k<probeMoves.size(); ++k)
            {
                const uint32 slot = probeMoves[k].second;
                const D3D12_BOX box = { uint32(k)*kSide, 0, 0, uint32(k+1)*kSide, kSide, kSide };
                list->CopyTextureRegion(&dst,(slot%probeGpuAtlas[0])*kSide,((slot/probeGpuAtlas[0])%probeGpuAtlas[1])*kSide,
                    (slot/(probeGpuAtlas[0]*probeGpuAtlas[1]))*kSide,&src,&box);
            }
        }
        if (ok)
        {
            const uint32 cells = uint32(probeCellUpdates.size()), rowPitch = pitch(size_t(cells)*4);
            probeStaging.assign(placed(rowPitch),0);
            for (uint32 k=0; k<cells; ++k) memcpy(probeStaging.data()+size_t(k)*4,&probeCellUpdates[k].second,4);
            ID3D12Resource *upload = nullptr; uint64 offset = 0;
            ok = api->m_Pipeline.UploadStructured(probeStaging.data(),probeStaging.size(),D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,fence,&upload,&offset);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset; src.PlacedFootprint.Footprint = {kProbeFormats[DX12_PROBE_T_INDIRECTION],cells,1,1,rowPitch};
            dst.pResource = probeTextures[DX12_PROBE_T_INDIRECTION].resource.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
            for (uint32 k=0; ok && k<cells; ++k)
            {
                const uint32 cell = probeCellUpdates[k].first;
                const D3D12_BOX box = { k, 0, 0, k+1, 1, 1 };
                list->CopyTextureRegion(&dst,cell%g.brickDims[0],(cell/g.brickDims[0])%g.brickDims[1],cell/(g.brickDims[0]*g.brickDims[1]),&src,&box);
            }
        }
        for (auto &texture : probeTextures)
            Transition(list,texture.resource.Get(),texture.state,kProbeReadState);
        if (!ok)
        {
            // The CPU maps already describe this submission's moves; without their uploads the grid cannot be trusted.
            ClearProbeGpu(); V_strncpy(status.probeError,"GPU residency: probe streaming upload failed",sizeof(status.probeError));
            Warning("Highres lightmaps: ambient probe grid unavailable (%s); PBR models use the engine ambient cube\n",status.probeError);
        }
    }
    bool InitializeUploads()
    {
        if (metadataUploaded) return true;
        if (!UploadBuffer(faceBuffer.Get(),faceState,faces.data(),faces.size()*sizeof(faces[0])) ||
            !UploadBuffer(tileBuffer.Get(),tileState,tiles.data(),tiles.size()*sizeof(tiles[0]))) return false;
        const auto &visibility=mode->visibility;
        // Disk .w is a validation sample count; the GPU consumes a receiver-local 32-entry live mask instead.
        std::vector<hlight::VisibilityEntryDisk> entries(visibility.entries,visibility.entries+visibility.record->entryCount);
        for (auto &entry : entries) entry.sampleCount=0;
        const auto maskRange=[&](uint32 first,uint32 count)
        {
            for (uint32 chunk=0;chunk<count;chunk+=32)
            {
                uint32 mask=0;
                for (uint32 bit=0;bit<std::min(32u,count-chunk);++bit)
                    if (entries[first+chunk+bit].encoding!=0) mask|=1u<<bit;
                entries[first+chunk].sampleCount=mask;
            }
        };
        for (uint32 f=0;f<visibility.record->faceCount;++f)
            maskRange(visibility.faces[f].firstEntry,visibility.faces[f].entryCount);
        for (uint32 m=0;m<visibility.record->meshCount;++m)
            maskRange(visibility.meshes[m].firstEntry,visibility.meshes[m].entryCount);
        if (!UploadBuffer(visibilityBuffers[0].Get(),visibilityStates[0],visibilityFaces.data(),visibilityFaces.size()*16) ||
            !UploadBuffer(visibilityBuffers[1].Get(),visibilityStates[1],entries.data(),entries.size()*sizeof(entries[0])) ||
            !UploadBuffer(visibilityBuffers[2].Get(),visibilityStates[2],visibility.payload,size_t(visibility.record->payloadBytes),0,false) ||
            !UploadBuffer(visibilityBuffers[3].Get(),visibilityStates[3],visibilityMeshes.data(),visibilityMeshes.size()*16)) return false;
        // Raw loads read whole uints: initialize the last partial word's unused bytes.
        if (visibility.record->payloadBytes & 3)
        {
            uint32 tail=0; const size_t end=size_t(visibility.record->payloadBytes)&~size_t(3);
            memcpy(&tail,visibility.payload+end,size_t(visibility.record->payloadBytes)-end);
            ID3D12Resource *upload=nullptr; uint64 offset=0; const uint64 fence=device->NextFenceValue();
            if (!api->m_Pipeline.UploadStructured(&tail,4,4,fence,&upload,&offset)) return false;
            Transition(device->CommandList(),visibilityBuffers[2].Get(),visibilityStates[2],D3D12_RESOURCE_STATE_COPY_DEST);
            device->CommandList()->CopyBufferRegion(visibilityBuffers[2].Get(),end,upload,offset,4);
        }
        // Append canonical overflow IDs without copying or repacking the dense R8 CPU payload.
        const size_t unbakedOffset=size_t((visibility.record->payloadBytes+3)&~uint64(3));
        if (!UploadBuffer(visibilityBuffers[2].Get(),visibilityStates[2],visibility.unbakedLightIndices,
            size_t(visibility.record->unbakedLightIndexCount)*sizeof(uint32),unbakedOffset,false)) return false;
        for (uint32 i=0;i<4;++i)
            Transition(device->CommandList(),visibilityBuffers[i].Get(),visibilityStates[i],
                (i==1 || i==2) ? kProbeReadState : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        for (uint32 p=0;p<mode->record->pageCount;++p)
        {
            if (pageGroup[p]==kNoPage) continue; // no native bumped receiver uses this optional page
            const auto &record=mode->pages[p]; auto &group=groups[pageGroup[p]];
            const uint32 copyWidth=std::min(record.width,group.width), copyHeight=std::min(record.height,group.height);
            const uint32 srcBytes = hlight::PagePixelBytes(record.format);
            const uint8 *src = file.base+record.pixelsOffset;
            const size_t stride = size_t(record.width)*srcBytes;
            const DXGI_FORMAT format = groupFormats[pageGroup[p]];
            auto &sun = sunGroups[pageGroup[p]];
            if (!Upload(group,pageSlice[p],0,0,copyWidth,copyHeight,format,hlight::PagePixelBytes(format),src,stride,sun.resource != nullptr)) return false;
            if (sun.resource && !Upload(sun,pageSlice[p],0,0,copyWidth,copyHeight,DXGI_FORMAT_R8_UNORM,1,src,stride,true)) return false;
        }
        for (auto &group : groups) if (group.resource) Transition(device->CommandList(),group.resource.Get(),group.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        for (auto &group : sunGroups) if (group.resource) Transition(device->CommandList(),group.resource.Get(),group.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        for (auto &page : pages)
        {
            if (!Upload(page.ids,0,0,0,page.ids.width,page.ids.height,DXGI_FORMAT_R32_UINT,4,reinterpret_cast<const uint8 *>(page.owners.data()),size_t(page.ids.width)*4)) return false;
            Transition(device->CommandList(),page.ids.resource.Get(),page.ids.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        if (!Upload(zeroDynamic,0,0,0,1,1,DXGI_FORMAT_R32G32B32A32_FLOAT,16,nullptr,0)) return false;
        Transition(device->CommandList(),zeroDynamic.resource.Get(),zeroDynamic.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        uint32 zero[kFailureBytes/sizeof(uint32)] = {}; ID3D12Resource *upload = nullptr; uint64 offset = 0; const uint64 fence = device->NextFenceValue();
        if (!api->m_Pipeline.UploadStructured(zero,sizeof(zero),sizeof(uint32),fence,&upload,&offset)) return false;
        api->m_Pipeline.RetainExternalResource(failureBuffer.Get(),fence);
        device->CommandList()->CopyBufferRegion(failureBuffer.Get(),0,upload,offset,sizeof(zero));
        Transition(device->CommandList(),failureBuffer.Get(),failureState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        metadataUploaded = true; return true;
    }
    bool UploadDynamics(uint32 pageIndex)
    {
        auto &page = pages[pageIndex];
        if (page.dirtyHead==kNoPage) return true;
        if (!page.dynamic.resource)
        {
            ID3D12Device *nativeDevice=device->NativeDevice();
            if (!MakeTexture(nativeDevice,page.dynamic,page.ids.width,page.ids.height,1,DXGI_FORMAT_R32G32B32A32_FLOAT) ||
                !Upload(page.dynamic,0,0,0,page.dynamic.width,page.dynamic.height,DXGI_FORMAT_R32G32B32A32_FLOAT,16,nullptr,0)) return false;
            status.gpuBytes+=CommittedBytes(nativeDevice,page.dynamic.resource.Get());
            TextureView(nativeDevice,page.dynamic.resource.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT,false,1,Slot(nativeDevice,page.descriptors.Get(),3));
            page.tableFence=page.constantsFence=page.retainedFence=0;
        }
        while (page.dirtyHead != kNoPage)
        {
            const uint32 f = page.dirtyHead;
            auto &dynamic = dynamics[f]; const auto &placement = atlas->placements[f];
            const auto &face = domain->faces[f]; const uint32 width = face.extents[0]+1, height = face.extents[1]+1;
            const uint32 paddedWidth=width+2, paddedHeight=height+2;
            const uint32 pitch=(paddedWidth*16+255)&~255u;
            // The capture can execute only the base plane even on a bumped allocation.
            // Uncaptured tail planes have never been written and stay zero.
            const size_t samples=size_t(width)*height*3;
            const uint32 capturedPlanes=uint32(dynamic.rgb.size()/samples);
            for (uint32 plane=0;plane<std::min(placement.planeCount,capturedPlanes);++plane)
            {
                const float *rgb=dynamic.rgb.data()+size_t(plane)*samples;
                for (uint32 row=0;row<paddedHeight;row+=128)
                {
                    const uint32 rows=std::min(128u,paddedHeight-row); const size_t bytes=(size_t(pitch)*rows+511)&~size_t(511);
                    if (bytes>scratch.size()) return false; memset(scratch.data(),0,bytes);
                    for (uint32 y=0;y<rows;++y) for (uint32 x=0;x<paddedWidth;++x)
                    {
                        const uint32 sx=std::min(width-1,x?x-1:0), sy=std::min(height-1,row+y?row+y-1:0);
                        float *dst=reinterpret_cast<float *>(scratch.data()+size_t(y)*pitch+x*16);
                        memcpy(dst,rgb+(size_t(sy)*width+sx)*3,12);
                    }
                    ID3D12Resource *upload=nullptr; uint64 offset=0; const uint64 fence=device->NextFenceValue();
                    if (!api->m_Pipeline.UploadStructured(scratch.data(),bytes,512,fence,&upload,&offset)) return false;
                    api->m_Pipeline.RetainExternalResource(page.dynamic.resource.Get(),fence);
                    Transition(device->CommandList(),page.dynamic.resource.Get(),page.dynamic.state,D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION src{},dst{}; src.pResource=upload; src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint.Offset=offset; src.PlacedFootprint.Footprint={DXGI_FORMAT_R32G32B32A32_FLOAT,paddedWidth,rows,1,pitch};
                    dst.pResource=page.dynamic.resource.Get(); dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    device->CommandList()->CopyTextureRegion(&dst,placement.origin[0]-1+plane*paddedWidth,placement.origin[1]-1+row,0,&src,nullptr);
                }
            }
            page.dirtyHead = dynamic.nextDirty;
            dynamic.nextDirty = kNoPage; dynamic.queued = false;
        }
        Transition(device->CommandList(),page.dynamic.resource.Get(),page.dynamic.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); return true;
    }
};
CHighresLightmapsDX12::CHighresLightmapsDX12() : m_Impl(new Impl) {}
CHighresLightmapsDX12::~CHighresLightmapsDX12() { Shutdown(); delete m_Impl; }
void CHighresLightmapsDX12::Initialize(CShaderDeviceDX12 *device,CShaderAPIDX12 *api)
{
    HighresStateLock lock(m_Impl->mutex); m_Impl->device=device; m_Impl->api=api;
    if (!m_Impl->bridgeAttempted)
    {
        m_Impl->bridgeAttempted=true;
        HlightEngineBridge::Initialize(g_pMaterialSystem, api->m_pMaterialHost, this);
    }
}
void CHighresLightmapsDX12::ReleaseDevice()
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    s.Poll(); // Caller has submitted/drained the old GPU device before releasing resources.
    s.ClearGpu(); s.ClearProbeGpu(); s.views.clear(); s.readbacks.clear(); s.polledFence=~uint64(0);
    if (s.mode && s.status.state!=DX12_HIGHRES_REJECTED) s.status.state=DX12_HIGHRES_PENDING;
    s.status.layoutGeneration=0; s.status.pageCount=0;
    s.device=nullptr; s.api=nullptr; // Native domains/assets/dynamic spans remain owned through restoration.
}
void CHighresLightmapsDX12::Shutdown()
{
    HlightEngineBridge::Shutdown(); HighresStateLock lock(m_Impl->mutex);
    m_Impl->JoinPrefetch(); m_Impl->prefetched.reset(); m_Impl->assets.reset();
    m_Impl->ClearGpu(); m_Impl->ClearProbes(); m_Impl->domain.reset(); m_Impl->atlas.reset();
    m_Impl->dynamics.clear(); m_Impl->views.clear(); m_Impl->readbacks.clear(); m_Impl->mode=nullptr;
    m_Impl->file={}; m_Impl->status={}; m_Impl->error[0]=0; m_Impl->mapPath[0]=0; m_Impl->device=nullptr; m_Impl->api=nullptr;
    m_Impl->enhancedRequired=false;
    m_Impl->bridgeAttempted=false;
}
void CHighresLightmapsDX12::OnNativeMapLoad(const char *mapName)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    s.patchMap[0]=0; // a rebaked .light of the same map is re-read
    char path[260];
    IFileSystem *fs=g_pShaderDeviceMgrDX12?g_pShaderDeviceMgrDX12->HostFileSystem():nullptr;
    if (!LightPath(mapName,path) || !LightExists(fs,path)) return;
    s.JoinPrefetch(); s.prefetched.reset();
    // Decoding and validating hundreds of MB overlaps the engine's collision/model loading on the main thread.
    try { s.prefetch=std::thread([&s,fs,held=s.assets,mapPath=std::string(path)]() mutable { s.prefetched=PrefetchAssets(fs,mapPath.c_str(),std::move(held)); }); }
    catch (const std::system_error &) {} // No worker: OnNativeDomain reads synchronously.
}
bool CHighresLightmapsDX12::SidecarLumpPatch(const char *mapName, HlightSidecarPatch &out)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!mapName || V_stricmp(mapName,s.patchMap))
    {
        V_strncpy(s.patchMap,mapName?mapName:"",sizeof(s.patchMap)); s.patchValid=false; s.patch={};
        IFileSystem *fs=g_pShaderDeviceMgrDX12?g_pShaderDeviceMgrDX12->HostFileSystem():nullptr; char path[260];
        if (mapName && LightPath(mapName,path) && LightExists(fs,path))
        {
            BspFile light(fs,path); ShadowMapBspLumpInfo lumps[HEADER_LUMPS]; uint32 offset,bytes,version,flags; bool compressed;
            std::vector<uint8> manifest; hlight::ManifestView view{}; char error[256];
            if (ShadowMap_ReadBspDirectory(BspFile::Read,&light,lumps,offset,bytes,version,compressed,flags) && !compressed &&
                version==hlight::kManifestVersion && bytes && bytes<=hlight::kMaxFileBytes)
            {
                manifest.resize(bytes);
                if (BspFile::Read(&light,offset,bytes,manifest.data()) &&
                    hlight::ValidateManifest(manifest.data(),bytes,flags,view,error,sizeof(error)))
                {
                    const hlight::ManifestModeView &mode=view.mode[SHADOWMAP_MODE_HDR];
                    s.patch.worldlightsCRC32=mode.record->worldlightsCRC32;
                    s.patch.removedWorldlights.assign(mode.removedWorldlights,mode.removedWorldlights+mode.removedWorldlightCount);
                    s.patchValid=true;
                }
            }
        }
    }
    if (s.patchValid) out=s.patch;
    return s.patchValid;
}
bool CHighresLightmapsDX12::OnNativeDomain(std::shared_ptr<const HlightNativeDomain> domain)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    try
    {
        // A reload of identical pak content adopts the held bundle; any other outcome releases it.
        std::shared_ptr<const MapAssets> held=std::move(s.assets);
        s.ClearGpu(); s.ClearProbes(); s.atlas.reset(); s.dynamics.clear(); s.mode=nullptr; s.file={}; s.status={}; s.error[0]=0;
        s.enhancedRequired=false;
        s.domain=std::move(domain);
        if (!s.domain || !s.domain->mapGeneration || !LightPath(s.domain->mapName,s.mapPath)) { s.Fail("Highres lightmaps: invalid native map domain"); return false; }
        s.status.nativeMapGeneration=s.domain->mapGeneration;
        s.status.faceLump=s.domain->faceLump; s.status.lightingLump=s.domain->lightingLump;
        IFileSystem *fs=g_pShaderDeviceMgrDX12?g_pShaderDeviceMgrDX12->HostFileSystem():nullptr;
        if (!LightExists(fs,s.mapPath)) return false; // No .light: the map runs on its own lighting.
        s.status.state=DX12_HIGHRES_PENDING;
        s.enhancedRequired=true;
        BspFile bsp(fs,s.mapPath); ShadowMapBspLumpInfo lumps[HEADER_LUMPS]; uint32 offset,bytes,version,flags; bool compressed;
        if (!ShadowMap_ReadBspDirectory(BspFile::Read,&bsp,lumps,offset,bytes,version,compressed,flags) || compressed)
        { s.Fail("Highres lightmaps: unreadable .light directory"); return false; }
        if (version != hlight::kManifestVersion) { s.Fail("Highres lightmaps: outdated .light; rebake with -restir_shadowmaps"); return false; }
        if (!bytes || bytes>hlight::kMaxFileBytes) { s.Fail("Highres lightmaps: invalid manifest range"); return false; }
        std::vector<uint8> manifest(bytes);
        if (!BspFile::Read(&bsp,offset,bytes,manifest.data())) { s.Fail("Highres lightmaps: cannot read manifest"); return false; }
        hlight::ManifestView manifestView{};
        if (!hlight::ValidateManifest(manifest.data(),bytes,flags,manifestView,s.error,sizeof(s.error))) { s.Fail(s.error); return false; }
        const uint32 nativeMode=s.domain->lightingLump==LUMP_LIGHTING?SHADOWMAP_MODE_LDR:
            s.domain->lightingLump==LUMP_LIGHTING_HDR?SHADOWMAP_MODE_HDR:SHADOWMAP_MODE_COUNT;
        if (nativeMode==SHADOWMAP_MODE_COUNT) { s.Fail("Highres lightmaps: unknown selected native lighting lump"); return false; }
        if (!manifestView.mode[nativeMode].runtime)
        {
            Warning("Highres lightmaps: %s holds HDR lighting only; the engine selected LDR, so the map keeps its own lighting\n",s.mapPath);
            s.enhancedRequired=false; s.status.state=DX12_HIGHRES_ORDINARY;
            return false;
        }
        if (!HlightEngineBridge::Supported()) { s.Fail(HlightEngineBridge::CompatibilityError()); return false; }
        const auto &pak=lumps[LUMP_PAKFILE];
        if (pak.uncompressedSize || !pak.filelen || pak.filelen>hlight::kMaxFileBytes) { s.Fail("Highres lightmaps: invalid .light pak range"); return false; }
        PakMember members[2]; char probePath[260];
        if (!LocateAssets(bsp,pak,manifestView.header->assetPath,probePath,members)) { s.Fail("Highres lightmaps: unreadable .light pak directory"); return false; }
        if (!members[0].found) { s.Fail("Highres lightmaps: manifest-named .light pak asset missing"); return false; }
        // The worker started at this load's first native lump normally finished during collision/model loading.
        COM_TimestampedLog("Highres lightmaps: assets - start");
        s.JoinPrefetch();
        std::shared_ptr<const MapAssets> prefetched=std::move(s.prefetched);
        if (held && held->Matches(members)) s.assets=std::move(held);
        else if (prefetched && prefetched->Matches(members)) s.assets=std::move(prefetched);
        else { held.reset(); prefetched.reset(); s.assets=BuildAssets(bsp,members,probePath); }
        COM_TimestampedLog("Highres lightmaps: assets - end");
        if (!s.assets->valid) { V_strncpy(s.error,s.assets->error,sizeof(s.error)); s.assets.reset(); s.Fail(s.error); return false; }
        s.file=s.assets->file;
        if (!hlight::ValidateManifestAsset(s.file,manifestView,s.error,sizeof(s.error))) { s.Fail(s.error); return false; }
        COM_TimestampedLog("Highres lightmaps: native domain - start");
        s.mode=hlight::FindMode(s.file,s.domain->faceLump,s.domain->lightingLump);
        if (!s.mode || s.mode->record->faceCount!=s.domain->faces.size()) { s.Fail("Highres lightmaps: effective face/lighting domain mismatch"); return false; }
        if (!s.mode->visibility.record || s.mode->visibility.record->faceCount!=s.domain->faces.size())
        { s.Fail("Highres lightmaps: required hybrid visibility domain missing"); return false; }
        bool manifestMode=false;
        for (uint32 m=0;m<SHADOWMAP_MODE_COUNT;++m)
        {
            const auto *record=manifestView.mode[m].record;
            if (manifestView.mode[m].runtime && record->faceLump==s.domain->faceLump && record->lightingLump==s.domain->lightingLump &&
                record->assetMode==uint32(s.mode-s.file.mode) && record->facesCRC32==s.mode->record->facesCRC32 &&
                record->lightingCRC32==s.mode->record->lightingCRC32 && record->lightingBytes==s.mode->record->lightingBytes)
            {
                const uint32 worldlights=record->worldlightsLump;
                if (worldlights>=HEADER_LUMPS || !s.domain->identityPresent[worldlights] ||
                    s.domain->identities[worldlights].lump!=worldlights ||
                    s.domain->identities[worldlights].crc32!=record->worldlightsCRC32)
                { s.Fail("Highres lightmaps: effective worldlight fingerprint missing or mismatched"); return false; }
                manifestMode=true;
            }
        }
        if (!manifestMode) { s.Fail("Highres lightmaps: manifest asset-mode mismatch"); return false; }
        cubemap_override::Directory cubemaps = {};
        const bool haveCubemaps = cubemap_override::ReadDirectory(BspFile::Read,&bsp,lumps,cubemaps);
        bool usingCubemaps = false;
        for (uint32 i=0;i<s.mode->record->identityCount;++i)
        {
            const auto &id=s.mode->identities[i];
            if (id.lump>=HEADER_LUMPS || !s.domain->identityPresent[id.lump])
            {
                char message[128];
                V_snprintf(message,sizeof(message),"Highres lightmaps: effective lump %u identity missing",id.lump);
                s.Fail(message); return false;
            }
            const auto &native=s.domain->identities[id.lump];
            if (native.lump!=id.lump || native.version!=id.version || native.bytes!=id.bytes || native.crc32!=id.crc32)
            {
                // The sidecar's lighting identities still name the untouched BSP. Only the
                // declared material remap may substitute a different effective fingerprint.
                const auto *r=haveCubemaps ? cubemaps.Find(id.lump) : nullptr;
                if (!r || native.lump!=id.lump || r->version!=id.version || native.version!=r->version ||
                    r->originalBytes!=id.bytes || r->originalCRC32!=id.crc32 || native.bytes!=r->bytes || native.crc32!=r->crc32)
                { s.Fail("Highres lightmaps: effective lump fingerprint mismatch"); return false; }
                usingCubemaps=true;
            }
        }
        if (usingCubemaps)
        {
            for (uint32 i=0;i<cubemaps.count;++i)
            {
                const auto &r=cubemaps.lumps[i];
                if (r.id==LUMP_FACES && s.domain->faceLump!=LUMP_FACES) continue;
                const auto &native=s.domain->identities[r.id];
                if (!s.domain->identityPresent[r.id] || native.lump!=r.id || native.version!=r.version ||
                    native.bytes!=r.bytes || native.crc32!=r.crc32)
                { s.Fail("Highres lightmaps: incomplete cubemap lump override"); return false; }
            }
        }
        s.dynamics.resize(s.domain->faces.size());
        for (uint32 f=0;f<s.domain->faces.size();++f)
        {
            const auto &native=s.domain->faces[f]; const auto &face=s.mode->faces[f];
            bool matchingExtents=true, matchingMins=true;
            for (uint32 axis=0;axis<2;++axis)
            {
                // The file canonicalizes the native -1 unlit sentinel to a one-sample
                // zero-extent domain. Actual eligibility is checked against the atlas.
                const uint32 extent=!face.styleCount && native.extents[axis]==hlight::kMissing?0:native.extents[axis];
                matchingExtents=matchingExtents && face.nativeExtents[axis]==extent;
                // dface_t stores 32-bit luxel mins; the engine keeps them as int16, so a face whose
                // lightmap vectors place it beyond +-32767 luxels arrives wrapped. Its native UVs
                // come from that wrapped value, which is the one the replacement follows.
                matchingMins=matchingMins && int16(face.nativeMins[axis])==native.mins[axis];
            }
            if (face.faceOrdinal!=f || !matchingMins || !matchingExtents ||
                (face.styleCount && ((face.flags^native.flags)&hlight::kFaceDisplacement)))
            {
                char message[256];
                V_snprintf(message,sizeof(message),"Highres lightmaps: immutable face metadata mismatch at face %u (.light ordinal %u mins %d,%d extents %u,%u styles %u flags 0x%x; map mins %d,%d extents %d,%d flags 0x%x)",
                    f,face.faceOrdinal,face.nativeMins[0],face.nativeMins[1],face.nativeExtents[0],face.nativeExtents[1],face.styleCount,face.flags,
                    native.mins[0],native.mins[1],int32(native.extents[0]),int32(native.extents[1]),native.flags);
                s.Fail(message); return false;
            }
            // Every native style must be one of the asset's authored styles. Their order may differ: a .light can sit
            // beside a BSP compiled by another VRAD, and only the asset's style list drives the high-resolution page.
            for (uint32 n=0;face.styleCount && n<4 && native.styles[n]!=255;++n)
            {
                uint32 authored=0;
                while (authored<face.styleCount && face.styles[authored]!=native.styles[n]) ++authored;
                if (authored==face.styleCount) { s.Fail("Highres lightmaps: native style missing from the asset"); return false; }
            }
        }
        s.SelectProbes();
        s.status.density=s.file.header->density; s.status.assetBytes=s.assets->members[0].uncompressedBytes; s.status.faceCount=s.mode->record->faceCount;
        COM_TimestampedLog("Highres lightmaps: native domain - end");
        return true;
    }
    catch (const std::bad_alloc &) { s.Fail("Highres lightmaps: insufficient owned CPU memory"); return false; }
}
void CHighresLightmapsDX12::OnNativeLevelInit(IMaterialSystem *pMaterials)
{
    Impl &s=*m_Impl;
    {
        HighresStateLock lock(s.mutex);
        if (s.device) s.device->RequestMapMemoryReport();
        // Same predicate the material DLL snapshots with (DX12ShadowmapSnapshot::Select). The engine cached this load's
        // materials before the domain existed (ordinary); materials kept from a receiver map carry receiver snapshots.
        const bool receiver = s.status.state==DX12_HIGHRES_PENDING || s.status.state==DX12_HIGHRES_READY ||
            s.status.state==DX12_HIGHRES_REJECTED || (s.device && s.device->Lighting().ReceiverFeatureGeneration());
        if (!pMaterials || !s.device || (!receiver && !s.receiverSnapshots))
        {
            if (s.api) s.api->WarmLevelShaderCombos();
            return;
        }
        s.receiverSnapshots = receiver;
    }
    // Re-snapshot without reparsing VMTs, before R_LevelInit builds world meshes from the materials' vertex formats.
    // Snapshots are routed by the committed PBR mode, so commit it first (FRAME_START then has nothing pending).
    COM_TimestampedLog("Highres lightmaps: material snapshots - start");
    QueryPbrMaterialModeDX12()->Commit();
    for (MaterialHandle_t h = pMaterials->FirstMaterial(); h != pMaterials->InvalidMaterial();
        h = pMaterials->NextMaterial(h))
    {
        IMaterial *material = pMaterials->GetMaterial(h);
        if (material && material->IsPrecached()) material->RefreshPreservingMaterialVars();
    }
    COM_TimestampedLog("Highres lightmaps: material snapshots - end");
    if (s.api) s.api->WarmLevelShaderCombos();
}
void CHighresLightmapsDX12::OnNativeAtlas(std::shared_ptr<const HlightNativeAtlas> atlas)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!s.mode || s.status.state==DX12_HIGHRES_REJECTED) return;
    try
    {
        if (!atlas || atlas->domain!=s.domain || !atlas->layoutGeneration || atlas->placements.size()!=s.domain->faces.size() || atlas->models.size()!=s.mode->record->modelCount) { s.Fail("Highres lightmaps: incomplete finalized native atlas"); return; }
        if (s.device && s.device->CommandList() && !s.CopyFailure()) { s.Fail("Highres lightmaps: atlas replacement validation retirement failed"); return; }
        COM_TimestampedLog("Highres lightmaps: native atlas - start");
        s.ClearGpu(); s.atlas=std::move(atlas); s.status.state=DX12_HIGHRES_PENDING;
        ID3D12Device *device=s.device?s.device->NativeDevice():nullptr; if (!device || !s.api) { s.Fail("Highres lightmaps: DX12 device unavailable"); return; }
        // Only the signed stock profile needs to bind a role to discover its handle.
        IShaderUtil *stockUtil = !s.atlas->allocationGeneration && g_pShaderDeviceMgrDX12 ?
            g_pShaderDeviceMgrDX12->HostShaderUtil() : nullptr;
        if (!s.atlas->allocationGeneration && !stockUtil)
        { s.Fail("Highres lightmaps: stock standard texture resolver unavailable"); return; }
        const StandardTextureId_t specialRoles[] = { TEXTURE_LIGHTMAP_FULLBRIGHT, TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT };
        for (uint32 role = 0; role < 2; ++role)
        {
            ShaderAPITextureHandle_t handle = s.atlas->white[role];
            if (stockUtil)
            {
                const ShaderAPITextureHandle_t saved = s.api->m_BoundTextures[SHADER_SAMPLER15];
                s.api->BindTexture(SHADER_SAMPLER15, INVALID_SHADERAPI_TEXTURE_HANDLE);
                stockUtil->BindStandardTexture(SHADER_SAMPLER15, specialRoles[role]);
                handle = s.api->m_BoundTextures[SHADER_SAMPLER15];
                s.api->BindTexture(SHADER_SAMPLER15, saved);
            }
            const auto *texture = s.api->FindTexture(handle);
            if (!texture || !texture->resource || !texture->allocationSerial)
            { s.Fail("Highres lightmaps: unresolved native fullbright role"); return; }
            for (const auto &page : s.atlas->pages) if (page.handle == handle)
            { s.Fail("Highres lightmaps: native fullbright role aliases an atlas page"); return; }
            s.specialPages[role] = {handle, texture->allocationSerial};
        }
        s.pages.resize(s.atlas->pages.size()); size_t scratchBytes=512;
        if (!MakeTexture(device,s.zeroDynamic,1,1,1,DXGI_FORMAT_R32G32B32A32_FLOAT)) { s.Fail("Highres lightmaps: zero companion residency failed"); return; }
        for (uint32 p=0;p<s.pages.size();++p)
        {
            const auto &native=s.atlas->pages[p]; auto &page=s.pages[p]; auto *texture=s.api->FindTexture(native.handle);
            if (!texture || !texture->resource || !texture->allocationSerial || texture->width!=int(native.width) || texture->height!=int(native.height) || texture->depth!=1 || native.width>16384 || native.height>16384 || !native.width || !native.height) { s.Fail("Highres lightmaps: stale native lightmap allocation"); return; }
            for (uint32 previous=0;previous<p;++previous) if (s.pages[previous].handle==native.handle) { s.Fail("Highres lightmaps: duplicate native page handle"); return; }
            // Owner lookup uses full native UV dimensions in cHlightRoute. Keep the R32 owner texture full-size;
            // cropping it would let valid native coordinates read beyond the SRV and fail closed with sun=0.
            const uint32 width=native.width, height=native.height;
            page.handle=native.handle; page.serial=texture->allocationSerial; page.nativeWidth=native.width; page.nativeHeight=native.height;
            page.owners.assign(size_t(width)*height,0);
            if (!MakeTexture(device,page.ids,width,height,1,DXGI_FORMAT_R32_UINT) || !Heap(device,page.descriptors,HIGHRES_ATLAS_SRV_COUNT)) { s.Fail("Highres lightmaps: native companion residency failed"); return; }
            scratchBytes=std::max(scratchBytes,size_t(width)*16*128+512);
        }
        s.faces.resize(s.domain->faces.size());
        // Validate full padded bumped allocations, not merely the owner/base rectangle.
        std::vector<std::vector<uint8>> occupied(s.pages.size());
        for (uint32 p=0;p<s.pages.size();++p) occupied[p].assign(s.pages[p].owners.size(),0);
        for (uint32 f=0;f<s.faces.size();++f)
        {
            const auto &face=s.mode->faces[f]; const auto &native=s.domain->faces[f]; const auto &place=s.atlas->placements[f]; auto &gpu=s.faces[f];
            const auto &model=s.mode->models[face.modelIndex]; const auto &range=s.atlas->models[face.modelIndex];
            if (range.firstFace!=model.firstFace || range.faceCount!=model.faceCount) { s.Fail("Highres lightmaps: model face-range mismatch"); return; }
            gpu.owner[0]=place.origin[0]|(place.origin[1]<<16);
            gpu.owner[1]=(native.extents[0]&0xffffu)|((native.extents[1]&0xffffu)<<16);
            gpu.owner[2]=face.flags; gpu.owner[3]=model.flags;
            if (!memcmp(model.bakedModelToWorld,kIdentityModel,sizeof(kIdentityModel))) gpu.owner[2]|=kGpuBakedIdentity;
            gpu.styles=face.styles[0]|(face.styles[1]<<8)|(face.styles[2]<<16)|(face.styles[3]<<24);
            memcpy(gpu.tiles,face.tiles,sizeof(gpu.tiles)); memcpy(gpu.bakedModelToWorld,model.bakedModelToWorld,sizeof(gpu.bakedModelToWorld));
            if (place.page<0) { if (place.planeCount) { s.Fail("Highres lightmaps: native special page has an allocation"); return; } continue; }
            const bool baked=(face.flags&hlight::kFaceHasLighting)!=0;
            if (uint32(place.page)>=s.pages.size() || (place.planeCount!=1 && place.planeCount!=4) ||
                !place.origin[0] || !place.origin[1]) { s.Fail("Highres lightmaps: invalid native face placement"); return; }
            if (!baked && native.styles[0]!=255)
            { s.Disable("Highres lightmaps: native lit face has no baked lightmap"); return; }
            if (baked && (place.planeCount==1 || !(face.flags&hlight::kFaceBumped)))
            {
                // Flat native allocations use the base plane. For legacy assets with no baked
                // directional tiles, a bumped allocation uses the same base irradiance in
                // every direction. Sun and selected-light visibility always use their own data.
                for (uint32 style=0;style<face.styleCount;++style)
                    for (uint32 plane=1;plane<hlight::kPlaneSlots;++plane)
                        gpu.tiles[style*hlight::kPlaneSlots+plane]=gpu.tiles[style*hlight::kPlaneSlots];
            }
            auto &page=s.pages[place.page]; const uint32 w=native.extents[0]+3,h=native.extents[1]+3,x=place.origin[0]-1,y=place.origin[1]-1;
            if (uint64(x)+uint64(w)*place.planeCount>page.ids.width || uint64(y)+h>page.ids.height) { s.Fail("Highres lightmaps: padded native allocation out of bounds"); return; }
            for (uint32 row=y;row<y+h;++row) for (uint32 column=x;column<x+w*place.planeCount;++column)
            {
                const size_t cell=size_t(row)*page.ids.width+column;
                if (occupied[place.page][cell]) { s.Fail("Highres lightmaps: overlapping native allocations"); return; }
                occupied[place.page][cell]=1; if (column<x+w) page.owners[cell]=f+1;
            }
            if (baked && !s.dynamics[f].rgb.empty())
            {
                s.dynamics[f].nextDirty = page.dirtyHead; s.dynamics[f].queued = true;
                page.dirtyHead = f; // Restore retains captured nonzero contributions and their subsequent whole-face zero.
            }
        }
        uint32 counts[4]={}, widths[4]={}, heights[4]={}, kinds=0;
        auto &formats=s.groupFormats;
        std::fill(std::begin(formats),std::end(formats),DXGI_FORMAT_R16G16B16A16_FLOAT);
        std::vector<std::array<uint32,2>> hdrUsed(s.mode->record->pageCount,{{0,0}});
        s.pageGroup.assign(s.mode->record->pageCount,kNoPage); s.pageSlice.resize(s.mode->record->pageCount);
        for (uint32 t=0;t<s.mode->record->tileCount;++t)
        {
            const auto &tile=s.mode->tiles[t]; auto &used=hdrUsed[tile.page];
            // The compact shelf is only needed where the runtime material actually asks
            // for directions. Preserve other pages (including the legacy layout) as before.
            if (s.mode->pages[tile.page].format==hlight::kR11G11B10Float &&
                s.atlas->placements[tile.faceOrdinal].planeCount!=4) continue;
            used[0]=std::max(used[0],tile.x+tile.width+1); used[1]=std::max(used[1],tile.y+tile.height+1);
        }
        bool grouped=true;
        for (uint32 p=0;p<s.mode->record->pageCount;++p)
        {
            auto &used=hdrUsed[p];
            if (!used[0]) continue;
            used[0]=PowerOfTwoExtent(used[0]); used[1]=PowerOfTwoExtent(used[1]);
            const DXGI_FORMAT format=DXGI_FORMAT(s.mode->pages[p].format);
            uint32 group=0; while (group<kinds && (formats[group]!=format || widths[group]!=used[0] || heights[group]!=used[1])) ++group;
            if (group==kinds)
            {
                if (kinds==4) { grouped=false; break; }
                formats[group]=format; widths[group]=used[0]; heights[group]=used[1]; ++kinds;
            }
            s.pageGroup[p]=group; s.pageSlice[p]=counts[group]++;
            if (counts[group]>D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) { grouped=false; break; }
        }
        // Collapse cropped extents if necessary. Legacy pages can mix four page sides;
        // v6 uses one side and at most two formats.
        if (!grouped)
        {
            memset(counts,0,sizeof(counts)); memset(widths,0,sizeof(widths)); memset(heights,0,sizeof(heights));
            for (uint32 p=0;p<s.mode->record->pageCount;++p)
            {
                if (!hdrUsed[p][0]) continue;
                const auto &page=s.mode->pages[p]; uint32 group=0;
                if (s.file.header->version==hlight::kLegacyVersion)
                {
                    while (group<4 && (2048u<<group)!=page.width) ++group;
                }
                else group=page.format==hlight::kR11G11B10Float ? 1 : 0;
                if (group==4 || counts[group]>=D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)
                { s.Fail("Highres lightmaps: invalid atlas page group"); return; }
                formats[group]=DXGI_FORMAT(page.format);
                s.pageGroup[p]=group; s.pageSlice[p]=counts[group]++;
                widths[group]=std::max(widths[group],PowerOfTwoExtent(hdrUsed[p][0]));
                heights[group]=std::max(heights[group],PowerOfTwoExtent(hdrUsed[p][1]));
            }
        }
        const bool compactAtlas = s.device->PerformanceTier() == SHADERAPIDX12_ADAPTER_TIER_LOW &&
            !CommandLine()->FindParm("-dx12novramfit") && !CommandLine()->FindParm("-dx12vramfullatlas") &&
            SupportsAtlasSampling(device,DXGI_FORMAT_R11G11B10_FLOAT) &&
            SupportsAtlasSampling(device,DXGI_FORMAT_R8_UNORM);
        int64 atlasBytesSaved = 0;
        uint32 widthLog[4]={}, heightLog[4]={};
        for (uint32 g=0;g<4;++g) if (counts[g])
        {
            if (compactAtlas && formats[g] == DXGI_FORMAT_R16G16B16A16_FLOAT)
            {
                if (!MakeTexture(device,s.sunGroups[g],widths[g],heights[g],counts[g],DXGI_FORMAT_R8_UNORM))
                { s.Fail("Highres lightmaps: sun atlas residency failed"); return; }
                formats[g] = DXGI_FORMAT_R11G11B10_FLOAT;
                s.separateSunRoute |= 16u << g;
            }
            if (!MakeTexture(device,s.groups[g],widths[g],heights[g],counts[g],formats[g])) { s.Fail("Highres lightmaps: HDR atlas residency failed"); return; }
            if (s.sunGroups[g].resource)
            {
                D3D12_RESOURCE_DESC original = s.groups[g].resource->GetDesc();
                original.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                atlasBytesSaved += int64(device->GetResourceAllocationInfo(0,1,&original).SizeInBytes);
                atlasBytesSaved -= int64(CommittedBytes(device,s.groups[g].resource.Get()) + CommittedBytes(device,s.sunGroups[g].resource.Get()));
            }
            widthLog[g]=ExtentLog2(widths[g]); heightLog[g]=ExtentLog2(heights[g]);
            const size_t rowPitch = (size_t(widths[g])*hlight::PagePixelBytes(formats[g])+255)&~size_t(255);
            scratchBytes=std::max(scratchBytes,rowPitch*128+512);
        }
        if (s.separateSunRoute) Msg("Highres lightmaps: compact color + sun atlas, %.2f MiB saved\n", atlasBytesSaved / 1048576.0);
        s.tiles.resize(s.mode->record->tileCount);
        for (uint32 t=0;t<s.tiles.size();++t)
        {
            const auto &tile=s.mode->tiles[t]; auto &gpu=s.tiles[t]; const uint32 group=s.pageGroup[tile.page];
            if (group==kNoPage) continue; // No published GPU face references this optional tile.
            gpu.address=group|(s.pageSlice[tile.page]<<2)|(widthLog[group]<<16)|(heightLog[group]<<20);
            gpu.origin=tile.x|(tile.y<<16); gpu.extent=tile.width|(tile.height<<16);
        }
        if (!Buffer(device,s.faces.size()*sizeof(s.faces[0]),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST,s.faceBuffer) ||
            !Buffer(device,s.tiles.size()*sizeof(s.tiles[0]),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST,s.tileBuffer) ||
            !Buffer(device,256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST,s.failureBuffer)) { s.Fail("Highres lightmaps: metadata residency failed"); return; }
        const auto &visibility=s.mode->visibility;
        s.visibilityFaces.resize(s.mode->record->faceCount);
        for (uint32 f=0;f<s.visibilityFaces.size();++f)
            s.visibilityFaces[f]={{visibility.faces[f].firstEntry,visibility.faces[f].entryCount,s.mode->faces[f].highWidth,s.mode->faces[f].highHeight}};
        s.visibilityMeshes.resize(visibility.record->meshCount);
        for (uint32 m=0;m<s.visibilityMeshes.size();++m)
            s.visibilityMeshes[m]={{visibility.meshes[m].firstEntry,visibility.meshes[m].entryCount,visibility.meshes[m].vertexCount,
                visibility.meshes[m].directPayloadBytes?hlight::kPropMeshHasBakedLocalDirect:0}};
        const uint64 unbakedBase=(visibility.record->payloadBytes+3)&~uint64(3);
        const uint64 rawBytes=unbakedBase+uint64(visibility.record->unbakedLightIndexCount)*sizeof(uint32);
        if (rawBytes>hlight::kMaxFileBytes) { s.Fail("Highres lightmaps: overflow visibility GPU range too large"); return; }
        for (uint32 i=0;i<visibility.record->unbakedFaceCount;++i)
        {
            const auto &unbaked=visibility.unbakedFaces[i]; auto &gpu=s.faces[unbaked.faceOrdinal];
            if (unbaked.lightCount>0xffffu) { s.Fail("Highres lightmaps: overflow face GPU count too large"); return; }
            const uint64 offset=unbakedBase+uint64(unbaked.firstLightIndex)*sizeof(uint32);
            // Existing owner metadata exposes empty lists without a separate directory fetch.
            gpu.owner[2]|=unbaked.lightCount<<16;
            gpu.owner[3]|=uint32(offset/4)<<1;
        }
        const uint64 visibilityBytes[4]={uint64(s.visibilityFaces.size())*16,uint64(visibility.record->entryCount)*16,rawBytes,uint64(s.visibilityMeshes.size())*16};
        if (!Heap(device,s.visibilityDescriptors,4)) { s.Fail("Highres lightmaps: visibility descriptor allocation failed"); return; }
        for (uint32 i=0;i<4;++i)
        {
            if (!Buffer(device,visibilityBytes[i],D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST,s.visibilityBuffers[i]))
            { s.Fail("Highres lightmaps: visibility residency failed"); return; }
            if (i!=2) BufferView(device,s.visibilityBuffers[i].Get(),uint32(visibilityBytes[i]/16),16,Slot(device,s.visibilityDescriptors.Get(),i));
            else
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC raw{}; raw.Format=DXGI_FORMAT_R32_TYPELESS;
                raw.ViewDimension=D3D12_SRV_DIMENSION_BUFFER; raw.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                raw.Buffer.NumElements=uint32(std::max<uint64>(1,visibilityBytes[i]/4)); raw.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
                device->CreateShaderResourceView(s.visibilityBuffers[i].Get(),&raw,Slot(device,s.visibilityDescriptors.Get(),i));
            }
        }
        s.scratch.resize(scratchBytes);
        s.status.gpuBytes=CommittedBytes(device,s.faceBuffer.Get())+CommittedBytes(device,s.tileBuffer.Get())+CommittedBytes(device,s.failureBuffer.Get());
        for (const auto &buffer:s.visibilityBuffers) s.status.gpuBytes+=CommittedBytes(device,buffer.Get());
        s.status.gpuBytes+=CommittedBytes(device,s.zeroDynamic.resource.Get());
        for (const auto &page:s.pages) s.status.gpuBytes+=CommittedBytes(device,page.ids.resource.Get())+CommittedBytes(device,page.dynamic.resource.Get());
        for (const auto &group:s.groups) s.status.gpuBytes+=CommittedBytes(device,group.resource.Get());
        for (const auto &group:s.sunGroups) s.status.gpuBytes+=CommittedBytes(device,group.resource.Get());
        for (uint32 p=0;p<s.pages.size();++p)
        {
            auto &page=s.pages[p]; TextureView(device,page.ids.resource.Get(),DXGI_FORMAT_R32_UINT,false,1,Slot(device,page.descriptors.Get(),0));
            BufferView(device,s.faceBuffer.Get(),uint32(s.faces.size()),sizeof(HlightFaceGpuDX12),Slot(device,page.descriptors.Get(),1));
            BufferView(device,s.tileBuffer.Get(),uint32(s.tiles.size()),sizeof(HlightTileGpuDX12),Slot(device,page.descriptors.Get(),2));
            TextureView(device,s.zeroDynamic.resource.Get(),DXGI_FORMAT_R32G32B32A32_FLOAT,false,1,Slot(device,page.descriptors.Get(),3));
            for (uint32 g=0;g<4;++g) TextureView(device,s.groups[g].resource.Get(),formats[g],true,s.groups[g].layers,Slot(device,page.descriptors.Get(),4+g));
            for (uint32 g=0;g<4;++g) TextureView(device,s.sunGroups[g].resource.Get(),DXGI_FORMAT_R8_UNORM,true,s.sunGroups[g].layers,Slot(device,page.descriptors.Get(),8+g));
        }
        if (!Heap(device,s.neutral.descriptors,HIGHRES_ATLAS_SRV_COUNT)) { s.Fail("Highres lightmaps: neutral descriptor allocation failed"); return; }
        s.neutral.ids.width=s.neutral.ids.height=1;
        TextureView(device,nullptr,DXGI_FORMAT_R32_UINT,false,1,Slot(device,s.neutral.descriptors.Get(),0));
        BufferView(device,nullptr,1,sizeof(HlightFaceGpuDX12),Slot(device,s.neutral.descriptors.Get(),1));
        BufferView(device,nullptr,1,sizeof(HlightTileGpuDX12),Slot(device,s.neutral.descriptors.Get(),2));
        TextureView(device,nullptr,DXGI_FORMAT_R32G32B32A32_FLOAT,false,1,Slot(device,s.neutral.descriptors.Get(),3));
        for (uint32 g=0;g<4;++g) TextureView(device,nullptr,DXGI_FORMAT_R16G16B16A16_FLOAT,true,1,Slot(device,s.neutral.descriptors.Get(),4+g));
        for (uint32 g=0;g<4;++g) TextureView(device,nullptr,DXGI_FORMAT_R8_UNORM,true,1,Slot(device,s.neutral.descriptors.Get(),8+g));
        // The immutable atlas is complete. Queue its fence-owned copies in
        // the loading transaction, not behind the first receiver's draw.
        if (s.device->IsRecordingOwner() && s.device->CommandList() && !s.InitializeUploads())
        { s.Fail("Highres lightmaps: native upload failed"); return; }
        // Publish only after every validation/allocation/descriptor succeeds.
        for (uint32 p=0;p<s.pages.size();++p) { auto *texture=s.api->FindTexture(s.pages[p].handle); texture->highresPage=p; texture->highresLayoutGeneration=s.atlas->layoutGeneration; }
        s.status.layoutGeneration=s.atlas->layoutGeneration; s.status.pageCount=uint32(s.pages.size()); s.status.state=DX12_HIGHRES_READY;
        COM_TimestampedLog("Highres lightmaps: native atlas - end");
    }
    catch (const std::bad_alloc &) { s.ClearGpu(); s.Fail("Highres lightmaps: insufficient atlas CPU memory"); }
}
void CHighresLightmapsDX12::OnNativeDynamic(uint64 generation,uint32 face,uint32 mask,uint32 width,uint32 height,const float *const rgb[4])
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!s.domain || generation!=s.domain->mapGeneration || !s.mode || s.status.state==DX12_HIGHRES_REJECTED) return;
    if (face>=s.dynamics.size() || width!=s.domain->faces[face].extents[0]+1 || height!=s.domain->faces[face].extents[1]+1) { s.Fail("Highres lightmaps: dynamic face identity mismatch"); return; }
    // Explicitly unlit owners use the untouched native samples, including any
    // executed legacy dynamics. They have no owned RGB planes to update.
    if (!(s.mode->faces[face].flags&hlight::kFaceHasLighting)) return;
    auto &dynamic=s.dynamics[face];
    const size_t samples=size_t(width)*height*3;
    // Capture executed native planes, not the authored tile count. Storage only grows
    // so that a subsequent base-only build can zero directional planes previously uploaded.
    const uint32 planes=(mask&14u) || dynamic.rgb.size()==samples*4 ? 4 : 1;
    if ((mask&~15u) || (!dynamic.rgb.empty() && dynamic.rgb.size()!=samples && dynamic.rgb.size()!=samples*4))
    { s.Fail("Highres lightmaps: invalid dynamic plane mask or storage"); return; }
    bool nonzero=false;
    for (uint32 plane=0;plane<planes;++plane) if (mask&(1u<<plane))
    {
        if (!rgb || !rgb[plane]) { s.Fail("Highres lightmaps: missing executed dynamic span"); return; }
        for (size_t i=0;i<samples;++i)
        {
            if (!std::isfinite(rgb[plane][i])) { s.Fail("Highres lightmaps: nonfinite executed dynamic RGB"); return; }
            nonzero=nonzero || rgb[plane][i]!=0.f;
        }
    }
    if (dynamic.rgb.size()!=samples*planes)
    {
        if (dynamic.rgb.empty() && !nonzero) return;
        try { dynamic.rgb.resize(samples*planes); }
        catch (const std::bad_alloc &) { s.Fail("Highres lightmaps: insufficient dynamic CPU memory"); return; }
    }
    for (uint32 plane=0;plane<planes;++plane)
    {
        float *out=dynamic.rgb.data()+plane*samples;
        if (!(mask&(1u<<plane))) memset(out,0,samples*sizeof(float));
        else memcpy(out,rgb[plane],samples*sizeof(float)); // preserve signed deltas; spans expire on return
    }
    if (s.atlas && !dynamic.queued && face < s.atlas->placements.size())
    {
        const int32 page = s.atlas->placements[face].page;
        if (page >= 0 && uint32(page) < s.pages.size())
        {
            dynamic.nextDirty = s.pages[page].dirtyHead; dynamic.queued = true;
            s.pages[page].dirtyHead = face;
        }
    }
}
void CHighresLightmapsDX12::OnNativeRetire(uint64 generation)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!s.domain || generation!=s.domain->mapGeneration) return;
    if (s.api) s.api->ReleaseLevelShaderPins();
    if (s.device && s.device->CommandList() && !s.CopyFailure()) s.Fail("Highres lightmaps: cannot retire GPU validation");
    s.ClearGpu(); s.ClearProbes(); s.domain.reset(); s.atlas.reset(); s.dynamics.clear(); s.mode=nullptr; s.file={}; s.status={}; s.error[0]=0; s.mapPath[0]=0;
    s.enhancedRequired=false; s.views.clear();
}
void CHighresLightmapsDX12::OnNativeResourceRelease(uint64 generation)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!s.domain || generation!=s.domain->mapGeneration || !s.mode) return;
    if (s.device && s.device->CommandList() && !s.CopyFailure()) s.Fail("Highres lightmaps: resource release validation retirement failed");
    const bool rejected = s.status.state == DX12_HIGHRES_REJECTED;
    s.ClearGpu(); if (!rejected) s.status.state=DX12_HIGHRES_PENDING;
    s.status.layoutGeneration=0; s.status.pageCount=0;
}
void CHighresLightmapsDX12::OnNativeFailure(const char *reason) { HighresStateLock lock(m_Impl->mutex); m_Impl->Reject(reason); }
void CHighresLightmapsDX12::DisableMap(const char *reason) { HighresStateLock lock(m_Impl->mutex); m_Impl->Fail(reason); }
bool CHighresLightmapsDX12::EnhancedMap() const { return m_Impl->mutex.enhancedPublished.load(std::memory_order_relaxed); }
bool CHighresLightmapsDX12::Rejected() const { return m_Impl->mutex.rejectedPublished.load(std::memory_order_relaxed); }
DX12HighresMapState CHighresLightmapsDX12::PublishedState(uint64 *nativeMapGeneration) const
{
    const uint64 packed = m_Impl->mutex.statePublished.load(std::memory_order_relaxed);
    if (nativeMapGeneration) *nativeMapGeneration = packed >> 2;
    return DX12HighresMapState(packed & 3);
}
void CHighresLightmapsDX12::GetStatus(DX12HighresMapStatus &out,char *error,int bytes)
{
    HighresStateLock lock(m_Impl->mutex); m_Impl->Poll(); out=m_Impl->status;
    if (error && bytes>0) V_strncpy(error,m_Impl->error,bytes);
}
bool CHighresLightmapsDX12::RequireMap(const char *map,DX12HighresMapStatus &out,char *error,int bytes)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex); char path[260];
    if (!LightPath(map,path)) s.Fail("Highres lightmaps: invalid requested map name");
    else if (!s.domain || V_stricmp(path,s.mapPath))
    {
        // Inspect only admission metadata. Never synthesize a domain or attach late.
        IFileSystem *fs=g_pShaderDeviceMgrDX12?g_pShaderDeviceMgrDX12->HostFileSystem():nullptr;
        if (LightExists(fs,path))
        {
            s.enhancedRequired=true;
            s.Fail(HlightEngineBridge::Supported()?"Highres lightmaps: native startup metadata unavailable; reload map":HlightEngineBridge::CompatibilityError());
        }
        else
        {
            if (!s.domain) { s.enhancedRequired=false; s.status={}; s.error[0]=0; }
            out={}; if (error && bytes>0) error[0]=0; return true;
        }
    }
    GetStatus(out,error,bytes);
    return out.state==DX12_HIGHRES_ORDINARY || out.state==DX12_HIGHRES_READY ||
        (out.state==DX12_HIGHRES_PENDING && s.mode && s.domain && !V_stricmp(path,s.mapPath));
}
void CHighresLightmapsDX12::BeginClientLevelShutdown() { HlightEngineBridge::BeginClientLevelShutdown(); }
void CHighresLightmapsDX12::EndClientLevelShutdown() { HlightEngineBridge::EndClientLevelShutdown(); }
bool CHighresLightmapsDX12::BeginClientResourceReadmission() { return HlightEngineBridge::BeginClientResourceReadmission(); }
void CHighresLightmapsDX12::EndClientResourceReadmission() { HlightEngineBridge::EndClientResourceReadmission(); }
void CHighresLightmapsDX12::ForgetTexture(ShaderAPITextureHandle_t handle,uint64 serial)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    auto *texture=s.api?s.api->FindTexture(handle):nullptr;
    if (!texture || texture->allocationSerial!=serial) return;
    bool associatedSpecial = false;
    for (auto &special : s.specialPages) if (special.handle == handle && special.serial == serial)
    { special = {}; associatedSpecial = true; }
    if (texture->highresPage==kNoPage && !associatedSpecial) return;
    texture->highresPage=kNoPage; texture->highresLayoutGeneration=0;
    // Only an associated native lightmap or explicit fullbright allocation begins replacement.
    if (s.mode && s.status.state==DX12_HIGHRES_READY) { s.status.state=DX12_HIGHRES_PENDING; s.status.layoutGeneration=0; }
}
void CHighresLightmapsDX12::BeginView(uint64 generation,const float styles[64])
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex); ViewStyles view{}; view.generation=generation;
    view.serial = s.nextViewSerial++;
    if (s.mode && (s.status.state != DX12_HIGHRES_READY || !s.domain || generation!=s.domain->mapGeneration || !styles))
        s.Fail("Highres lightmaps: view outside ready native generation");
    if (styles) for (uint32 i=0;i<64;++i) { if (!std::isfinite(styles[i]) || styles[i]<0) s.Fail("Highres lightmaps: invalid lightstyle snapshot"); view.values[i]=styles[i]; }
    try { s.views.push_back(view); }
    catch (const std::bad_alloc &) { s.Fail("Highres lightmaps: nested view storage allocation failed"); }
}
void CHighresLightmapsDX12::EndView()
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (s.mode && !s.CopyFailure()) s.Fail("Highres lightmaps: GPU validation readback allocation failed");
    if (!s.views.empty()) s.views.pop_back(); else if (s.mode) s.Fail("Highres lightmaps: unbalanced nested view");
}
bool CHighresLightmapsDX12::PrepareVisibilityDraw(D3D12_CPU_DESCRIPTOR_HANDLE lightingTable)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex); s.Poll();
    if (!s.mode) return !s.enhancedRequired;
    if (s.status.state!=DX12_HIGHRES_READY || !s.device || !s.api || !s.device->CommandList() ||
        !s.visibilityDescriptors || !s.InitializeUploads())
    { s.Fail("Highres lightmaps: immutable hybrid visibility unavailable"); return false; }
    const uint64 fence=s.device->NextFenceValue();
    if (s.visibilityRetainedFence!=fence)
    {
        for (auto &buffer:s.visibilityBuffers) s.api->m_Pipeline.RetainExternalResource(buffer.Get(),fence);
        s.visibilityRetainedFence=fence;
    }
    lightingTable.ptr+=SIZE_T(DX12_LIGHTING_T_VISIBILITY_FACES)*s.device->NativeDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s.device->NativeDevice()->CopyDescriptorsSimple(4,lightingTable,s.visibilityDescriptors->GetCPUDescriptorHandleForHeapStart(),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}
bool CHighresLightmapsDX12::ResolveStaticPropMesh(const DX12StaticPropReceiver &receiver,
    uint64 meshToken,uint32 directory[4],uint32 &meshIndex)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    if (!s.mode || s.status.state!=DX12_HIGHRES_READY || s.views.empty() ||
        !s.domain || s.views.back().generation!=s.domain->mapGeneration) return false;
    const auto &visibility=s.mode->visibility;
    return ResolveStaticPropMeshDX12(receiver,meshToken,visibility.props,visibility.record->propCount,
        visibility.meshes,visibility.record->meshCount,directory,meshIndex);
}
bool CHighresLightmapsDX12::GetStaticPropDirect(uint32 meshIndex,StaticPropDirectMetadataDX12 &metadata)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    metadata={};
    if (!s.mode || s.status.state!=DX12_HIGHRES_READY || !s.mode->visibility.record ||
        meshIndex>=s.mode->visibility.record->meshCount)
    { s.Fail("Highres lightmaps: static-prop direct mesh domain unavailable"); return false; }
    const auto &visibility=s.mode->visibility;
    if (!ReadStaticPropDirectMetadataDX12(visibility,visibility.meshes[meshIndex],
        metadata.direct,metadata.styles,metadata.styleCount))
    { s.Fail("Highres lightmaps: invalid admitted static-prop direct metadata"); return false; }
    return true;
}
bool CHighresLightmapsDX12::PrepareDraw(uint32 samplerMask,const float modelToWorld[12],const DrawIdentity &draw,CPipelineCacheDX12::BindingInputDX12 &input)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex); s.Poll();
    if (!s.mode || !samplerMask) return true;
    if (s.status.state!=DX12_HIGHRES_READY || !s.atlas || !s.device->CommandList() || s.views.empty() || s.views.back().generation!=s.domain->mapGeneration)
    {
        char reason[256];
        V_snprintf(reason,sizeof(reason),"Highres lightmaps: receiver outside native/view scope (state=%u atlas=%u list=%u views=%u native=%llu view=%llu)",
            unsigned(s.status.state),unsigned(bool(s.atlas)),unsigned(s.device->CommandList()!=nullptr),unsigned(s.views.size()),
            static_cast<unsigned long long>(s.domain?s.domain->mapGeneration:0),
            static_cast<unsigned long long>(s.views.empty()?0:s.views.back().generation));
        s.Fail(reason); return false;
    }
    uint32 pageIndex=kNoPage; bool neutral=false;
    for (uint32 sampler=0;sampler<16;++sampler) if (samplerMask&(1u<<sampler))
    {
        const ShaderAPITextureHandle_t handle=s.api->m_BoundTextures[sampler];
        const auto *texture=s.api->FindTexture(handle);
        bool white = false;
        if (texture) for (const auto &special : s.specialPages)
            white |= handle == special.handle && texture->allocationSerial == special.serial && special.serial != 0;
        if (white)
        {
            if (!texture || !texture->resource || pageIndex!=kNoPage) { s.Fail("Highres lightmaps: invalid or mixed native special page roles"); return false; }
            neutral=true; continue;
        }
        if (neutral || !texture || texture->highresPage>=s.pages.size() || texture->highresLayoutGeneration!=s.atlas->layoutGeneration ||
            texture->allocationSerial!=s.pages[texture->highresPage].serial || texture->id!=s.pages[texture->highresPage].handle ||
            (pageIndex!=kNoPage && pageIndex!=texture->highresPage))
        {
            s.Fail("Highres lightmaps: missing original native sampler association"); return false;
        }
        pageIndex=texture->highresPage;
    }
    if ((!neutral && pageIndex==kNoPage) || samplerMask&0xffff0000u || !modelToWorld) { s.Fail("Highres lightmaps: invalid native sampler-role metadata"); return false; }
    auto &page=neutral?s.neutral:s.pages[pageIndex]; auto &pipeline=s.api->m_Pipeline; const uint64 fence=s.device->NextFenceValue();
    if (!neutral) s.NoteDraw(draw,fence,pageIndex);
    if (!s.InitializeUploads() || (!neutral && !s.UploadDynamics(pageIndex))) { s.Fail("Highres lightmaps: native upload failed"); return false; }
    if (!pipeline.ReserveResourceDescriptors(HIGHRES_ATLAS_SRV_COUNT+32+16,fence)) { s.Fail("Highres lightmaps: descriptor residency failed"); return false; }
    const uint64 heap=pipeline.ResourceHeapGeneration();
    if (page.tableFence!=fence || page.table.generation!=heap)
    {
        page.table=pipeline.AllocateTransientResources(HIGHRES_ATLAS_SRV_COUNT,fence); if (page.table.count!=HIGHRES_ATLAS_SRV_COUNT) { s.Fail("Highres lightmaps: descriptor table allocation failed"); return false; }
        s.device->NativeDevice()->CopyDescriptorsSimple(HIGHRES_ATLAS_SRV_COUNT,page.table.cpu,page.descriptors->GetCPUDescriptorHandleForHeapStart(),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); page.tableFence=fence;
    }
    if (!neutral && page.retainedFence != fence)
    {
        pipeline.RetainExternalResource(page.ids.resource.Get(),fence);
        if (page.dynamic.resource) pipeline.RetainExternalResource(page.dynamic.resource.Get(),fence); page.retainedFence=fence;
    }
    if (s.commonRetainedFence != fence)
    {
        pipeline.RetainExternalResource(s.faceBuffer.Get(),fence);
        pipeline.RetainExternalResource(s.tileBuffer.Get(),fence);
        pipeline.RetainExternalResource(s.failureBuffer.Get(),fence);
        pipeline.RetainExternalResource(s.zeroDynamic.resource.Get(),fence);
        for (auto &group:s.groups) if (group.resource) pipeline.RetainExternalResource(group.resource.Get(),fence);
        for (auto &group:s.sunGroups) if (group.resource) pipeline.RetainExternalResource(group.resource.Get(),fence);
        s.commonRetainedFence=fence;
    }
    if (page.constantsFence != fence || page.constantsView != s.views.back().serial ||
        memcmp(page.constantsModel,modelToWorld,sizeof(page.constantsModel)))
    {
        DrawConstants constants{}; constants.cHlightRoute[0]=neutral?0:page.dynamic.resource?3:1;
        if (!neutral) constants.cHlightRoute[0] |= s.separateSunRoute;
        constants.cHlightRoute[1]=neutral?1:page.nativeWidth; constants.cHlightRoute[2]=neutral?1:page.nativeHeight;
        constants.cHlightRoute[3]=neutral?0:pageIndex+1;
        memcpy(constants.cHlightModelToWorld,modelToWorld,sizeof(constants.cHlightModelToWorld));
        // A translated, unrotated brush goes through SetupMatrixOrgAngles in the
        // engine. Its cos(0) approximation leaves the diagonal a few ULPs off
        // one. Canonicalize only the pose key, not the geometry transform: keep
        // translation and every nonzero rotation exact for moved receivers.
        auto &pose = constants.cHlightModelToWorld;
        if (!pose[0][1] && !pose[0][2] && !pose[1][0] && !pose[1][2] && !pose[2][0] && !pose[2][1] &&
            fabsf(pose[0][0]-1) <= 4*FLT_EPSILON && fabsf(pose[1][1]-1) <= 4*FLT_EPSILON && fabsf(pose[2][2]-1) <= 4*FLT_EPSILON)
            pose[0][0] = pose[1][1] = pose[2][2] = 1;
        memcpy(constants.cHlightStyles,s.views.back().values.data(),sizeof(constants.cHlightStyles));
        if (!pipeline.UploadTransient(&constants,sizeof(constants),512,256,fence,page.constantsAddress)) { s.Fail("Highres lightmaps: draw constants residency failed"); return false; }
        page.constantsFence=fence; page.constantsView=s.views.back().serial;
        memcpy(page.constantsModel,modelToWorld,sizeof(page.constantsModel));
    }
    input.highresConstants=page.constantsAddress;
    input.highresAbi=true; input.highresTable=page.table;
    input.highresFailure=s.failureBuffer->GetGPUVirtualAddress(); s.failureUsed=true; return true;
}
bool CHighresLightmapsDX12::PrepareProbeDraw(CPipelineCacheDX12::BindingInputDX12 &input)
{
    Impl &s=*m_Impl; HighresStateLock lock(s.mutex);
    auto &pipeline=s.api->m_Pipeline; ID3D12Device *device=s.device->NativeDevice(); const uint64 fence=s.device->NextFenceValue();
    if (s.probeMode && !s.probeResident && !s.status.probeError[0]) s.MakeProbesResident();
    if (s.probeResident && s.probeStreaming) s.StreamProbes(fence);
    const bool grid=s.probeResident;
    ComPtr<ID3D12DescriptorHeap> &views=grid?s.probeViews:s.probeNullViews;
    if (!views && Heap(device,views,DX12_PROBE_TABLE_COUNT))
        for (uint32 i=0;i<DX12_PROBE_TABLE_COUNT;++i) Texture3DView(device,nullptr,kProbeFormats[i],Slot(device,views.Get(),i));
    if (!views || !pipeline.ReserveResourceDescriptors(DX12_PROBE_TABLE_COUNT+32+16,fence)) return false;
    const uint64 heap=pipeline.ResourceHeapGeneration();
    if (s.probeTableFence!=fence || s.probeTable.generation!=heap)
    {
        s.probeTable=pipeline.AllocateTransientResources(DX12_PROBE_TABLE_COUNT,fence); if (s.probeTable.count!=DX12_PROBE_TABLE_COUNT) return false;
        device->CopyDescriptorsSimple(DX12_PROBE_TABLE_COUNT,s.probeTable.cpu,views->GetCPUDescriptorHandleForHeapStart(),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); s.probeTableFence=fence;
    }
    if (grid && s.probeRetainedFence!=fence)
    {
        for (const auto &texture : s.probeTextures) pipeline.RetainExternalResource(texture.resource.Get(),fence);
        s.probeRetainedFence=fence;
    }
    if (s.probeConstantsFence!=fence)
    {
        DX12ProbeConstantsV1 constants{}; // all zero: cProbeBricks.w = 0 disables the grid
        if (grid)
        {
            const hprobe::GridDisk &g=*s.probeMode->grid;
            for (uint32 axis=0;axis<3;++axis)
            {
                constants.cProbeOrigin[axis]=g.origin[axis]; constants.cProbeBricks[axis]=g.brickDims[axis];
                constants.cProbeAtlas[axis]=1.f/float(s.probeGpuAtlas[axis]*hprobe::kBrickProbes); constants.cProbeAtlasBricks[axis]=s.probeGpuAtlas[axis];
            }
            constants.cProbeOrigin[3]=1.f/g.spacing; constants.cProbeBricks[3]=1; constants.cProbeAtlas[3]=0.25f*g.spacing;
        }
        if (!pipeline.UploadTransient(&constants,sizeof(constants),256,256,fence,s.probeConstantsAddress)) return false;
        s.probeConstantsFence=fence;
    }
    input.probeAbi=true; input.probeTable=s.probeTable; input.probeConstants=s.probeConstantsAddress; return true;
}
}
