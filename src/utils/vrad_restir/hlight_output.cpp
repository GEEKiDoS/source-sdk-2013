#include "hspot_bsp.h"
//========= Copyright Valve Corporation, All rights reserved. ============//
#include <DirectXPackedVector.h> // before the Source min/max macros
#include "hlight_output.h"
#include "bsp_output.h"
#include "restir_scene_internal.h"
#include "restir_staticprops.h"
#include "restir_baked_direct.h"
#include "restir_byte_buffer.h"
#include "ambient_probes.h"
#include "restir_vulkan.h"
#include "vrad_restir.h"
#include "bsplib.h"
#include "bsp21_format.h"
#include "cubemap_lump_override.h"
#include "filesystem_tools.h"
#include "tier1/utldict.h"
#include "tier1/utlbuffer.h"
#include "tier1/lzmaDecoder.h"
#include "zip_utils.h"
#include "gamebspfile.h"
#include <windows.h>
#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

extern int numworldlightsHDR;
extern dworldlight_t dworldlightsHDR[MAX_MAP_WORLDLIGHTS];

namespace
{
struct ModeStorage
{
    hlight::ModeDisk record;
    bool active;
    CUtlVector<hlight::LumpIdentity> identities;
    CUtlVector<hlight::ModelDisk> models;
    CUtlVector<hlight::FaceDisk> faces;
    CUtlVector<hlight::TileDisk> tiles;
    CUtlVector<hlight::PageDisk> pages;
    CUtlVector<byte> pixels;
    CUtlVector<byte> directionalPixels; // packed directions for faces whose BSP lightmap was flat
    CUtlVector<byte> hspotBytes;
    CUtlVector<ShadowMapLightDisk> lights;
    hlight::VisibilitySetDisk visibility;
    CUtlVector<hlight::FaceVisibilityDisk> visibilityFaces;
    CUtlVector<hlight::VisibilityEntryDisk> visibilityEntries;
    CUtlVector<hlight::PropVisibilityDisk> visibilityProps;
    CUtlVector<hlight::PropMeshVisibilityDisk> visibilityMeshes;
    CUtlVector<hlight::UnbakedFaceDisk> unbakedFaces;
    CUtlVector<uint32> unbakedLightIndices;
    CUtlVector<byte> visibilityPayload, faceSupport;
    bool visibilityPropsCaptured;
    ReSTIRAmbientProbeGrid probes; bool probesCaptured;
    void Clear(bool preserveProbes = false)
    {
        hspotBytes.Purge();
        active = false;
        memset(&record,0,sizeof(record)); identities.Purge(); models.Purge(); faces.Purge();
        tiles.Purge(); pages.Purge(); pixels.Purge(); lights.Purge();
        directionalPixels.Purge();
        memset(&visibility,0,sizeof(visibility)); visibility.sunLightIndex = -1;
        visibilityFaces.Purge(); visibilityEntries.Purge(); visibilityProps.Purge(); visibilityMeshes.Purge();
        unbakedFaces.Purge(); unbakedLightIndices.Purge();
        visibilityPayload.Purge(); faceSupport.Purge(); visibilityPropsCaptured = false;
        if (!preserveProbes) { probes.Purge(); probesCaptured = false; }
    }
};
ModeStorage s_Storage; // the single HDR mode of the .light
uint32 s_Density = 0;
char s_AssetPath[256];
bool s_Prepared = false;
// The map's own HDR worldlights as loaded, before the ambient stage edits their flags: the selected lights are matched
// against these records, and the manifest binds to the CRC of the lump bytes exactly as the engine loads them.
CUtlVector<dworldlight_t> s_InputWorldlights;
uint32 s_InputWorldlightsCRC32 = 0;
// -restir_sunscale: the selected sun carries the scaled intensity, its BSP worldlight the authored one.
float s_SunScale = 1.0f;
bool Fail(const char *why)
{
    Warning("Hlight: %s\n",why); return false;
}
bool FailSize(const char *section, uint64 required)
{
    Warning("Hlight: %s requires %llu bytes; signed BSP-pak limit is %llu bytes (0x7fffffff)\n",
        section,(unsigned long long)required,(unsigned long long)hlight::kMaxFileBytes);
    return false;
}
// maps/<name>.hprobe: the ambient probe grids paired to the .hlight asset. s_AssetPath is a manifest-validated or
// generated maps/<name>.hlight, so the suffix swap cannot fail.
void ProbePath(char (&out)[256])
{
    hprobe::ProbeAssetPath(s_AssetPath,out,sizeof(out));
}
void Identity(ModeStorage &m, uint32 lump, const void *data, uint32 bytes, uint32 version = 0)
{
    hlight::LumpIdentity id = {lump,version,bytes,ShadowMap_CRC32(data,bytes),0};
    m.identities.AddToTail(id);
}
void GeometryIdentities(ModeStorage &m)
{
    Identity(m,1,dplanes,numplanes*sizeof(dplane_t));
    Identity(m,2,dtexdata,numtexdata*sizeof(dtexdata_t));
    Identity(m,3,dvertexes,numvertexes*sizeof(dvertex_t));
    Identity(m,6,texinfo.Base(),texinfo.Count()*sizeof(texinfo_t));
    Identity(m,12,dedges,numedges*sizeof(dedge_t));
    Identity(m,13,dsurfedges,numsurfedges*sizeof(int));
    Identity(m,14,dmodels,nummodels*sizeof(dmodel_t));
    Identity(m,26,g_dispinfo.Base(),g_dispinfo.Count()*sizeof(ddispinfo_t));
    Identity(m,33,g_DispVerts.Base(),g_DispVerts.Count()*sizeof(CDispVert));
    Identity(m,43,g_TexDataStringData.Base(),g_TexDataStringData.Count());
    Identity(m,44,g_TexDataStringTable.Base(),g_TexDataStringTable.Count()*sizeof(int));
    Identity(m,48,g_DispTris.Base(),g_DispTris.Count()*sizeof(CDispTri));
}
void FinalIdentities(ModeStorage &m)
{
    m.identities.RemoveAll(); GeometryIdentities(m);
    m.record.faceLump = LUMP_FACES_HDR; m.record.lightingLump = LUMP_LIGHTING_HDR;
    m.record.faceVersion = LUMP_FACES_VERSION; m.record.lightingVersion = LUMP_LIGHTING_VERSION;
    m.record.faceBytes = numfaces_hdr*sizeof(dface_t); m.record.lightingBytes = dlightdataHDR.Count();
    m.record.facesCRC32 = ShadowMap_CRC32(dfaces_hdr,(uint32)m.record.faceBytes);
    m.record.lightingCRC32 = ShadowMap_CRC32(dlightdataHDR.Base(),dlightdataHDR.Count());
    Identity(m,m.record.faceLump,dfaces_hdr,(uint32)m.record.faceBytes,m.record.faceVersion);
    Identity(m,m.record.lightingLump,dlightdataHDR.Base(),dlightdataHDR.Count(),m.record.lightingVersion);
    for (int i = 1; i < m.identities.Count(); ++i)
    {
        hlight::LumpIdentity id = m.identities[i]; int j = i;
        while (j > 0 && m.identities[j-1].lump > id.lump) { m.identities[j] = m.identities[j-1]; --j; }
        m.identities[j] = id;
    }
}
// Checked round-to-nearest-even IEEE binary16. Radiance must never be clipped
// to the half maximum or silently made black after an overflow/NaN.
bool Half(float value, uint16 &out)
{
    if (!ShadowMap_IsFiniteFloat(value) || value < 0 || value > 65504.0f) return false;
    if (value == 0) { out = 0; return true; }
    uint32 bits; memcpy(&bits,&value,4);
    int exponent = int((bits>>23)&255)-127+15;
    uint32 mantissa = bits&0x7fffff;
    if (exponent <= 0)
    {
        if (exponent < -10) { out = 0; return true; }
        mantissa |= 0x800000;
        const int shift = 14-exponent;
        const uint32 truncated = mantissa>>shift, remainder = mantissa&((1u<<shift)-1), midpoint = 1u<<(shift-1);
        out = uint16(truncated+(remainder > midpoint || (remainder == midpoint && (truncated&1))));
    }
    else
    {
        uint32 rounded = (uint32(exponent)<<10)+(mantissa>>13);
        const uint32 remainder = mantissa&8191;
        rounded += remainder > 4096 || (remainder == 4096 && (rounded&1));
        if (rounded >= 0x7c00) return false;
        out = uint16(rounded);
    }
    return true;
}
bool Append(CUtlVector<byte> &out, const void *data, uint64 count, uint64 &offset)
{
    const uint64 start = (uint64(out.Count())+15)&~uint64(15);
    if (start+count > hlight::kMaxFileBytes) return FailSize("asset",start+count);
    if (!ReSTIR_EnsureByteCapacity(out,start+count)) return Fail("asset byte capacity exceeds signed limit");
    const int old = out.Count(); out.SetCount((int)(start+count));
    memset(out.Base()+old,0,(size_t)(start-old));
    if (count) memcpy(out.Base()+start,data,(size_t)count);
    offset = start; return true;
}
// The grid section is written straight from the vectors: one aligned section, no staging copy of the grid.
bool AppendProbeGrid(CUtlVector<byte> &out, const ReSTIRAmbientProbeGrid &g, uint64 &offset)
{
    const uint64 start = (uint64(out.Count())+15)&~uint64(15), bytes = hprobe::GridBytes(g.grid);
    if (start+bytes > hlight::kMaxFileBytes) return FailSize("probe asset",start+bytes);
    if (!ReSTIR_EnsureByteCapacity(out,start+bytes)) return Fail("probe asset byte capacity exceeds signed limit");
    const int old = out.Count(); out.SetCount((int)(start+bytes));
    memset(out.Base()+old,0,(size_t)(start-old));
    byte *at = out.Base()+start;
    memcpy(at,&g.grid,sizeof(g.grid)); at += sizeof(g.grid);
    memcpy(at,g.indirection.Base(),g.indirection.Count()*sizeof(uint32)); at += g.indirection.Count()*sizeof(uint32);
    memcpy(at,g.dc.Base(),g.dc.Count()*sizeof(uint32)); at += g.dc.Count()*sizeof(uint32);
    memcpy(at,g.bands.Base(),g.bands.Count()); at += g.bands.Count();
    memcpy(at,g.validity.Base(),g.validity.Count()); at += g.validity.Count();
    memcpy(at,g.freeDistance.Base(),g.freeDistance.Count()*sizeof(uint32));
    offset = start; return true;
}
// The .hprobe pak member: the grid of the single mode, bound to that exact .hlight by its CRC and the mode's identity.
bool BuildProbeAsset(const hlight::FileView &lightmaps, CUtlVector<byte> &file)
{
    const ModeStorage &m = s_Storage;
    if (!m.probesCaptured) return Fail("ambient probe grid was not captured");
    uint64 fileBytes = sizeof(hprobe::FileHeader);
    if (!ReSTIR_AddByteSectionSize(fileBytes,sizeof(hprobe::ModeDisk)) ||
        !ReSTIR_AddByteSectionSize(fileBytes,hprobe::GridBytes(m.probes.grid)))
        return Fail("probe asset exceeds the signed pak member limit");
    hprobe::FileHeader header; memset(&header,0,sizeof(header));
    header.magic = hprobe::kMagic; header.version = hprobe::kVersion; header.headerBytes = sizeof(header);
    header.endian = hprobe::kEndian; header.hlightCRC32 = lightmaps.header->crc32; header.modeCount = 1;
    file.EnsureCapacity(int(fileBytes));
    file.SetCount(sizeof(header)); memset(file.Base(),0,file.Count());
    hprobe::ModeDisk record; memset(&record,0,sizeof(record));
    if (!Append(file,&record,sizeof(record),header.modesOffset)) return false;
    const hlight::ModeDisk &identity = *lightmaps.mode[0].record;
    record.faceLump = identity.faceLump; record.lightingLump = identity.lightingLump;
    record.facesCRC32 = identity.facesCRC32; record.lightingCRC32 = identity.lightingCRC32;
    record.lightingBytes = identity.lightingBytes; record.brickCount = m.probes.grid.brickCount;
    if (!AppendProbeGrid(file,m.probes,record.gridOffset)) return false;
    memcpy(file.Base()+header.modesOffset,&record,sizeof(record));
    header.fileBytes = file.Count(); memcpy(file.Base(),&header,sizeof(header));
    reinterpret_cast<hprobe::FileHeader *>(file.Base())->crc32 = hprobe::FileCRC32(file.Base(),file.Count());
    hprobe::FileView probes; char error[256];
    if (!hprobe::ValidateFile(file.Base(),file.Count(),probes,error,sizeof(error)) ||
        !hprobe::ValidatePair(probes,lightmaps,error,sizeof(error))) return Fail(error);
    return true;
}
bool AddVisibilityPlane(ModeStorage &m, uint32 light, const byte *values, uint32 count)
{
    if (!count || !values) return Fail("empty visibility receiver plane");
    hlight::VisibilityEntryDisk e = {light,values[0],0,0};
    bool uniform = true;
    for (uint32 i = 1; i < count; ++i) if (values[i] != values[0]) { uniform = false; break; }
    if (!uniform)
    {
        const uint64 at = (uint64(m.visibilityPayload.Count())+3)&~uint64(3);
        if (at+count > hlight::kMaxFileBytes) return FailSize("visibility payload",at+count);
        if (!ReSTIR_EnsureByteCapacity(m.visibilityPayload,at+count)) return Fail("visibility byte capacity exceeds signed limit");
        const int old = m.visibilityPayload.Count(); m.visibilityPayload.SetCount(int(at+count));
        memset(m.visibilityPayload.Base()+old,0,size_t(at-old));
        memcpy(m.visibilityPayload.Base()+at,values,count);
        e.encoding = hlight::kVisibilityDense; e.payloadByteOffset = uint32(at); e.sampleCount = count;
    }
    m.visibilityEntries.AddToTail(e); return true;
}
// Bounding-box distance rejects only finite spherical support. Cone intersection
// is deliberately retained: corner-only cone tests can miss interior influence.
// Unbounded authored lights are never omitted, even if their fade could bound them.
bool FaceSupportsLight(const ShadowMapLightDisk &l, const Vector &mins, const Vector &maxs)
{
    if (l.light.radius <= 0) return true;
    double distance2 = 0;
    for (int a = 0; a < 3; ++a)
    {
        const double d = l.light.origin[a] < mins[a] ? double(mins[a])-l.light.origin[a] :
            (l.light.origin[a] > maxs[a] ? double(l.light.origin[a])-maxs[a] : 0.0);
        distance2 += d*d;
    }
    return distance2 <= double(l.light.radius)*l.light.radius;
}
struct FaceDirectStorage
{
    int styles[MAXLIGHTMAPS], sourceSlots[MAXLIGHTMAPS], count;
    CUtlVector<Vector> values;
    CUtlVector<uint32> unbaked;
};
bool BuildFaceDirect(const ReSTIRScene &scene, const ReSTIRLightmapResult &result,
    const ReSTIRGpuFace &face, FaceDirectStorage &out)
{
    out.count = 0;
    const uint64 sampleCount = uint64(face.luxelW)*face.luxelH;
    if (sampleCount*face.numChannels*MAXLIGHTMAPS > INT_MAX)
        return Fail("baked direct face scratch exceeds signed sample indexing");
    const int samples = int(sampleCount), planeValues = samples*face.numChannels;
    for (int s = 0; s < face.numStyles; ++s)
    {
        if (!scene.IsReceiverStyle(face.styles[s])) continue;
        if (out.count == MAXLIGHTMAPS)
        {
            Warning("Hlight: receiver style overflow face=%d styles=%d,%d,%d,%d + %d\n",
                face.dface,out.styles[0],out.styles[1],out.styles[2],out.styles[3],face.styles[s]);
            return Fail("dense face exceeds four receiver styles");
        }
        out.styles[out.count] = face.styles[s]; out.sourceSlots[out.count++] = s;
    }
    // The native BSP remains untouched for shadow-map bakes, so its authored style
    // slots are still the renderer's domain. Keep every native style in the asset
    // palette even when it has no receiver RGB; selected-only slots may therefore
    // carry only baked direct data (or an empty tile), but are never absent.
    if (face.dface < 0 || face.dface >= numfaces_hdr) return Fail("dense face native style domain invalid");
    const dface_t &native = g_pFaces[face.dface];
    for (int nativeSlot = 0; nativeSlot < MAXLIGHTMAPS && native.styles[nativeSlot] != 255; ++nativeSlot)
    {
        const int style = native.styles[nativeSlot];
        int slot = 0; while (slot < out.count && out.styles[slot] != style) ++slot;
        if (slot < out.count) continue;
        if (out.count == MAXLIGHTMAPS) return Fail("native face styles exceed dense palette");
        int source = -1;
        for (int s = 0; s < face.numStyles; ++s)
            if (face.styles[s] == style) { source = s; break; }
        out.styles[out.count] = style; out.sourceSlots[out.count++] = source;
    }
    out.values.SetCount(out.count*planeValues);
    if (out.values.Count()) memset(out.values.Base(),0,out.values.Count()*sizeof(Vector));
    if (!scene.shadowLights.Count()) return true;
    if (scene.localDirectPositions.Count() != scene.luxels.Count() ||
        scene.localDirectNormals.Count() != scene.luxels.Count() ||
        uint64(scene.localDirectBumpNormals.Count()) != uint64(scene.luxels.Count())*3)
        return Fail("local direct surface/frame domain incomplete");
    CUtlVector<Vector> contribution; contribution.SetCount(planeValues);
    for (int li = 0; li < scene.shadowLights.Count(); ++li)
    {
        const ShadowMapLightDisk &light = scene.shadowLights[li];
        if (light.light.type == emit_skylight) continue;
        if (result.localVisibility.Count() != scene.shadowLights.Count() ||
            result.localVisibility[li].Count() != scene.luxels.Count())
            return Fail("local direct requires complete baked visibility");
        bool nonzero = false;
        for (int j = 0; j < samples; ++j)
        {
            const int luxel = face.firstLuxel+j;
            const byte visibility = result.localVisibility[li][luxel];
            if (!visibility)
            {
                for (int p = 0; p < face.numChannels; ++p) contribution[p*samples+j] = vec3_origin;
                continue;
            }
            Vector L, radiance = ReSTIR_BakedLocalRadiance(light,scene.localDirectPositions[luxel],L);
            radiance *= float(visibility)/255.0f;
            const Vector N = scene.localDirectNormals[luxel];
            for (int p = 0; p < face.numChannels; ++p)
            {
                const Vector value = radiance*ReSTIR_BakedLocalAngular(L,p ? scene.localDirectBumpNormals[3*luxel+p-1] : N);
                if (!value.IsValid() || value.x < 0 || value.y < 0 || value.z < 0) return Fail("nonfinite baked local diffuse");
                contribution[p*samples+j] = value;
                nonzero = nonzero || value.x > 0 || value.y > 0 || value.z > 0;
            }
        }
        if (!nonzero) continue;
        int slot = 0; while (slot < out.count && out.styles[slot] != light.light.style) ++slot;
        if (slot == out.count)
        {
            if (out.count == MAXLIGHTMAPS)
            {
                out.unbaked.AddToTail(uint32(li));
                continue;
            }
            out.styles[slot] = light.light.style; out.sourceSlots[slot] = -1;
            for (int s = 0; s < face.numStyles; ++s) if (face.styles[s] == light.light.style) out.sourceSlots[slot] = s;
            ++out.count; out.values.SetCount(out.count*planeValues);
            memset(out.values.Base()+slot*planeValues,0,planeValues*sizeof(Vector));
        }
        for (int j = 0; j < planeValues; ++j) out.values[slot*planeValues+j] += contribution[j];
    }
    return true;
}
bool CaptureWorldVisibility(ModeStorage &m, const ReSTIRScene &scene, const ReSTIRLightmapResult &result)
{
    const bool locals = m.lights.Count() > int(m.visibility.sunLightIndex >= 0);
    if ((locals && result.localVisibility.Count() != m.lights.Count()) ||
        (!locals && result.localVisibility.Count())) return Fail("local visibility incomplete geometric grid");
    if (locals)
        for (int li = 0; li < m.lights.Count(); ++li)
            if (result.localVisibility[li].Count() != (li == m.visibility.sunLightIndex ? 0 : scene.luxels.Count()))
                return Fail("local visibility incomplete light plane");
    m.visibility.selectedLightCount = m.lights.Count();
    m.visibility.selectedLightsCRC32 = ShadowMap_CRC32(m.lights.Base(),m.lights.Count()*sizeof(ShadowMapLightDisk));
    m.visibility.faceCount = m.faces.Count();
    const uint64 supportBytes = (uint64(m.faces.Count())*m.lights.Count()+7)/8;
    if (supportBytes > hlight::kMaxFileBytes) return FailSize("visibility support directory",supportBytes);
    m.faceSupport.SetCount(int(supportBytes));
    if (supportBytes) memset(m.faceSupport.Base(),0,size_t(supportBytes));
    CUtlVector<Vector> faceMins, faceMaxs; faceMins.SetCount(m.faces.Count()); faceMaxs.SetCount(m.faces.Count());
    for (int i = 0; i < m.faces.Count(); ++i)
    {
        faceMins[i].Init(FLT_MAX,FLT_MAX,FLT_MAX); faceMaxs[i].Init(-FLT_MAX,-FLT_MAX,-FLT_MAX);
    }
    for (int ti = 0; ti < scene.triangles.Count(); ++ti)
    {
        const ReSTIRGpuTriangle &t = scene.triangles[ti];
        if (t.face < 0 || t.face >= m.faces.Count()) continue;
        for (int a = 0; a < 3; ++a)
        {
            faceMins[t.face][a] = MIN(faceMins[t.face][a],MIN(t.v0[a],MIN(t.v1[a],t.v2[a])));
            faceMaxs[t.face][a] = MAX(faceMaxs[t.face][a],MAX(t.v0[a],MAX(t.v1[a],t.v2[a])));
        }
    }
    int unbakedFace = 0;
    for (int i = 0; i < m.faces.Count(); ++i)
    {
        hlight::FaceVisibilityDisk fd = {uint32(i),uint32(m.visibilityEntries.Count()),0,0};
        const hlight::UnbakedFaceDisk *fallback = unbakedFace < m.unbakedFaces.Count() &&
            m.unbakedFaces[unbakedFace].faceOrdinal == uint32(i) ? &m.unbakedFaces[unbakedFace++] : NULL;
        const int sf = scene.dfaceToFace[i];
        if (sf >= 0 && locals)
        {
            const ReSTIRGpuFace &f = scene.faces[sf];
            const uint32 count = f.luxelW*f.luxelH;
            Vector mins = faceMins[i], maxs = faceMaxs[i];
            for (uint32 j = 0; j < count; ++j)
            {
                const Vector4D &o = scene.sunVisibilityOrigins[f.firstLuxel+j];
                for (int a = 0; a < 3; ++a) { mins[a] = MIN(mins[a],o[a]); maxs[a] = MAX(maxs[a],o[a]); }
            }
            for (int li = 0; li < m.lights.Count(); ++li)
            {
                bool unbaked = false;
                if (fallback)
                    for (uint32 j = 0; j < fallback->lightCount; ++j)
                        if (m.unbakedLightIndices[fallback->firstLightIndex+j] == uint32(li)) { unbaked = true; break; }
                if (li == m.visibility.sunLightIndex || (!unbaked && !FaceSupportsLight(m.lights[li],mins,maxs))) continue;
                const byte *plane = result.localVisibility[li].Base()+f.firstLuxel;
                if (!AddVisibilityPlane(m,li,plane,count)) return false;
                const uint64 bit = uint64(i)*m.lights.Count()+li;
                m.faceSupport[int(bit>>3)] |= byte(1u<<(bit&7)); ++fd.entryCount;
            }
        }
        m.visibilityFaces.AddToTail(fd);
    }
    return true;
}
bool CapturePropVisibility(ModeStorage &m)
{
    if (m.visibilityPropsCaptured) return true;
    const ReSTIRPropVisibilityData *data = ReSTIR_GetStaticPropVisibility();
    if (!data || data->selectedLightCount != uint32(m.lights.Count())) return Fail("static prop visibility missing or selected-light mismatch");
    m.visibilityProps.AddVectorToTail(data->props);
    m.visibilityMeshes.AddVectorToTail(data->meshes);
    for (int mi = 0; mi < m.visibilityMeshes.Count(); ++mi)
    {
        hlight::PropMeshVisibilityDisk &mesh = m.visibilityMeshes[mi];
        const uint32 first = mesh.firstEntry; mesh.firstEntry = m.visibilityEntries.Count();
        for (uint32 ei = first; ei < first+mesh.entryCount; ++ei)
        {
            const hlight::VisibilityEntryDisk &e = data->entries[ei];
            if (e.encoding != hlight::kVisibilityDense || e.sampleCount != mesh.vertexCount ||
                uint64(e.payloadByteOffset)+e.sampleCount > uint32(data->payload.Count()))
                return Fail("invalid static prop visibility scatter");
            if (!AddVisibilityPlane(m,e.selectedLightIndex,data->payload.Base()+e.payloadByteOffset,e.sampleCount)) return false;
        }
        if (mesh.directPayloadBytes)
        {
            if (uint64(mesh.directPayloadByteOffset)+mesh.directPayloadBytes > uint32(data->payload.Count()))
                return Fail("invalid static prop direct scatter");
            const uint32 sourceOffset = mesh.directPayloadByteOffset;
            const uint64 aligned = (uint64(m.visibilityPayload.Count())+3)&~uint64(3);
            const uint64 end = aligned+mesh.directPayloadBytes;
            if (!ReSTIR_EnsureByteCapacity(m.visibilityPayload,end)) return Fail("static prop direct exceeds signed payload limit");
            const int old = m.visibilityPayload.Count(); m.visibilityPayload.SetCount(int(end));
            memset(m.visibilityPayload.Base()+old,0,size_t(aligned-old));
            memcpy(m.visibilityPayload.Base()+aligned,data->payload.Base()+sourceOffset,mesh.directPayloadBytes);
            mesh.directPayloadByteOffset = uint32(aligned);
        }
    }
    m.visibilityPropsCaptured = true;
    m.visibility.propCount = m.visibilityProps.Count(); m.visibility.meshCount = m.visibilityMeshes.Count();
    return true;
}
// One lump of a v19-v21 BSP file exactly as the engine's lump loader hands it to its consumers: the stored bytes,
// LZMA-decoded when the lump is compressed, from the LDR stand-in on a map without HDR lighting (kShadowMapLdrStandIns).
// Version-21 worldlights stay 100-byte records here.
bool ReadEngineLump(const char *path, int lump, CUtlVector<byte> &out)
{
    out.RemoveAll();
    FILE *file = fopen(path,"rb");
    if (!file) return Fail("cannot reopen the input BSP");
    Bsp21Header header; bool read = fread(&header,sizeof(header),1,file) == 1;
    uint32 offset = 0, stored = 0, length = 0;
    if (read && header.ident == BSP21_IDENT && header.version == BSP21_VERSION)
    {
        const Bsp21Lump *lumps = header.lumps;
        if (ShadowMap_NeedsLdrStandIns(lumps[LUMP_FACES_HDR].length,lumps[LUMP_LIGHTING_HDR].length,lumps[LUMP_LIGHTING].length))
            lump = int(ShadowMap_LdrStandInSource(uint32(lump)));
        offset = lumps[lump].offset; stored = lumps[lump].length; length = lumps[lump].uncompressedLength;
    }
    else if (read && header.ident == BSP21_IDENT && header.version >= 19 && header.version <= 20)
    {
        const lump_t *lumps = reinterpret_cast<const dheader_t &>(header).lumps;
        if (ShadowMap_NeedsLdrStandIns(uint32(lumps[LUMP_FACES_HDR].filelen),uint32(lumps[LUMP_LIGHTING_HDR].filelen),uint32(lumps[LUMP_LIGHTING].filelen)))
            lump = int(ShadowMap_LdrStandInSource(uint32(lump)));
        const lump_t &l = lumps[lump];
        offset = uint32(l.fileofs); stored = uint32(l.filelen); length = uint32(l.uncompressedSize);
    }
    else read = false;
    CUtlVector<byte> bytes; bytes.SetCount(int(MIN(stored,uint32(INT_MAX))));
    read = read && stored <= uint32(INT_MAX) && length <= uint32(INT_MAX) && !fseek(file,long(offset),SEEK_SET) &&
        (!stored || fread(bytes.Base(),stored,1,file) == 1);
    fclose(file);
    if (!read) return Fail("unreadable input BSP lump");
    if (!length) { out.Swap(bytes); return true; }
    if (stored < sizeof(lzma_header_t) || !CLZMA::IsCompressed(bytes.Base()) || CLZMA::GetActualSize(bytes.Base()) != length)
        return Fail("malformed compressed input BSP lump");
    out.SetCount(int(length));
    if (CLZMA::Uncompress(bytes.Base(),out.Base()) != length) return Fail("input BSP lump LZMA decode failed");
    return true;
}
// Record indices of the map's own HDR worldlights that carry a selected light. The selected records were built from
// the same entities, so the complete worldlight identity is available; a selected light without a counterpart removes nothing.
void MatchRemovedWorldlights(const CUtlVector<ShadowMapLightDisk> &lights, CUtlVector<uint32> &removed)
{
    removed.RemoveAll();
    CUtlVector<bool> used; used.SetCount(s_InputWorldlights.Count());
    for (int i = 0; i < used.Count(); ++i) used[i] = false;
    for (int li = 0; li < lights.Count(); ++li)
    {
        const dworldlight_t &want = lights[li].light;
        const Vector wantIntensity = want.type == emit_skylight && s_SunScale > 0.0f ? want.intensity / s_SunScale : want.intensity;
        int match = -1;
        for (int i = 0; i < s_InputWorldlights.Count() && match < 0; ++i)
        {
            const dworldlight_t &have = s_InputWorldlights[i];
            if (used[i] || have.type != want.type || have.style != want.style) continue;
            const float intensityScale = MAX(1.0f, wantIntensity.LengthSqr());
            if (have.origin.DistToSqr(want.origin) <= 0.25f &&
                have.normal.DistToSqr(want.normal) <= 1e-6f &&
                have.intensity.DistToSqr(wantIntensity) <= 1e-8f * intensityScale)
                match = i;
        }
        if (match < 0)
        {
            Warning("Hlight: selected light %d (type %d, style %d) has no counterpart in the BSP's worldlights\n",li,want.type,want.style);
            continue;
        }
        used[match] = true;
    }
    for (int i = 0; i < used.Count(); ++i) if (used[i]) removed.AddToTail(uint32(i));
    Msg("Hlight: %d of %d selected lights matched to BSP worldlights (dropped from the engine's lump at load)\n",removed.Count(),lights.Count());
}

// Texture lumps are emitted as their untouched loaded prefix followed by clones.
// Face lumps keep their original indexing and need a private copy only if modified.
struct CubemapOverrides
{
    struct Payload
    {
        const void *head, *tail;
        uint32 headBytes, tailBytes;
    };
    cubemap_override::Directory directory = {};
    Payload payloads[cubemap_override::kMaxLumps];
    CUtlVector<texinfo_t> infos;
    CUtlVector<dtexdata_t> textures;
    CUtlVector<char> strings;
    CUtlVector<int> offsets;
    CUtlVector<dface_t> hdrFaces, ldrFaces;

    bool Build(const ReSTIROptions &options, IZip &zip);

private:
    bool BindFaces(const dface_t *source, int count, const char *map, const CUtlVector<const char *> &materials,
        const CUtlVector<Vector> &probes, IZip &zip, CUtlVector<dface_t> &faces, int &bound);
    int CloneTexture(int original, int probe, const char *map, const char *material, IZip &zip);
    template<class T> void AppendLump(uint32 id, const T *original, int count, const CUtlVector<T> &clones)
    {
        const uint32 originalBytes = count*sizeof(T), cloneBytes = clones.Count()*sizeof(T);
        CRC32_t crc; CRC32_Init(&crc); CRC32_ProcessBuffer(&crc,original,originalBytes);
        CRC32_t originalCRC = crc; CRC32_Final(&originalCRC);
        CRC32_ProcessBuffer(&crc,clones.Base(),cloneBytes); CRC32_Final(&crc);
        payloads[directory.count] = {original,clones.Base(),originalBytes,cloneBytes};
        directory.lumps[directory.count++] = {id,0,originalBytes,originalCRC,originalBytes+cloneBytes,crc};
    }
    void FaceLump(uint32 id, const dface_t *original, int count, const CUtlVector<dface_t> &replacement)
    {
        const uint32 bytes = count*sizeof(*original), crc = ShadowMap_CRC32(original,bytes);
        const dface_t *effective = replacement.Count() ? replacement.Base() : original;
        payloads[directory.count] = {effective,nullptr,bytes,0};
        directory.lumps[directory.count++] =
            {id,LUMP_FACES_VERSION,bytes,crc,bytes,effective == original ? crc : ShadowMap_CRC32(effective,bytes)};
    }
    CUtlMap<int,int> infoClones{DefLessFunc(int)}, textureClones{DefLessFunc(int)};
};

int ClosestCubemap(const dface_t &face, const CUtlVector<Vector> &probes)
{
    if (face.planenum >= numplanes || face.numedges < 3 || face.firstedge < 0 ||
        face.firstedge > numsurfedges-face.numedges) return -1;
    Vector center(0,0,0);
    for (int e = 0; e < face.numedges; ++e)
    {
        const int surfedge = dsurfedges[face.firstedge+e];
        if (surfedge <= -numedges || surfedge >= numedges) return -1;
        const int vertex = surfedge < 0 ? dedges[-surfedge].v[1] : dedges[surfedge].v[0];
        if (vertex >= numvertexes || !dvertexes[vertex].point.IsValid()) return -1;
        center += dvertexes[vertex].point;
    }
    center *= 1.0f/face.numedges;
    // VBSP writes the face's already-oriented planenum; side is its low bit, not another flip.
    const Vector &normal = dplanes[face.planenum].normal;
    if (!center.IsValid() || !normal.IsValid() || normal.LengthSqr() == 0) return -1;
    int nearest = -1, front = -1;
    float nearestDistance = FLT_MAX, frontDistance = FLT_MAX;
    for (int i = 0; i < probes.Count(); ++i)
    {
        const Vector delta = probes[i]-center;
        const float distance = delta.LengthSqr();
        if (distance < nearestDistance) { nearest = i; nearestDistance = distance; }
        if (distance < frontDistance && DotProduct(delta,normal) >= 0) { front = i; frontDistance = distance; }
    }
    // VBSP's nearest-overall fallback, with ties left at the first authored sample.
    return front >= 0 ? front : nearest;
}

int CubemapOverrides::CloneTexture(int original, int probe, const char *map, const char *material, IZip &zip)
{
    const int key = original*MAX_MAP_CUBEMAPSAMPLES+probe;
    const int found = textureClones.Find(key);
    if (found != textureClones.InvalidIndex()) return textureClones[found];
    if (numtexdata+textures.Count() >= MAX_MAP_TEXDATA ||
        g_TexDataStringTable.Count()+offsets.Count() >= MAX_MAP_TEXDATA_STRING_TABLE)
    {
        Fail("cubemap clones exceed BSP texdata or texture string table limits; narrow the material set with -restir_cubemap_materials or -restir_cubemap_exclude");
        return -1;
    }
    char name[TEXTURE_NAME_LENGTH];
    const int length = V_snprintf(name,sizeof(name),"maps/%s/%s%d_%d",map,cubemap_override::kPatchPrefix,original,probe);
    if (length >= sizeof(name))
    {
        Fail("cubemap patch exceeds BSP texture name length");
        return -1;
    }
    if (length+1 > MAX_MAP_TEXDATA_STRING_DATA-g_TexDataStringData.Count()-strings.Count())
    {
        Fail("cubemap clones exceed BSP texture string data limit; narrow the material set with -restir_cubemap_materials or -restir_cubemap_exclude");
        return -1;
    }
    char pakName[sizeof(name)+sizeof("materials/.vmt")];
    V_snprintf(pakName,sizeof(pakName),"materials/%s.vmt",name);
    if (FileExistsInPak(GetPakFile(),pakName) || (g_pFileSystem && g_pFileSystem->FileExists(pakName)))
    {
        Warning("Hlight: generated cubemap patch would shadow an existing material: %s\n",pakName);
        return -1;
    }
    char includeName[MAX_PATH];
    V_strncpy(includeName,material,sizeof(includeName)); V_FixSlashes(includeName,'/');
    const int *origin = g_CubemapSamples[probe].origin;
    char patch[2*MAX_PATH+128];
    const int patchBytes = V_snprintf(patch,sizeof(patch),
        "\"Patch\"\n{\n\t\"include\" \"materials/%s.vmt\"\n\t\"insert\"\n\t{\n\t\t\"$envmap\" \"maps/%s/c%d_%d_%d\"\n\t}\n}\n",
        includeName,map,origin[0],origin[1],origin[2]);
    if (patchBytes >= sizeof(patch)) { Fail("cubemap patch material is too long"); return -1; }
    zip.AddBufferToZip(pakName,patch,patchBytes,false,IZip::eCompressionType_None);

    dtexdata_t clone = dtexdata[original];
    clone.nameStringTableID = g_TexDataStringTable.Count()+offsets.Count();
    offsets.AddToTail(g_TexDataStringData.Count()+strings.Count());
    strings.AddMultipleToTail(length+1,name);
    const int index = numtexdata+textures.AddToTail(clone);
    textureClones.Insert(key,index);
    return index;
}

bool CubemapOverrides::BindFaces(const dface_t *source, int count, const char *map,
    const CUtlVector<const char *> &materials, const CUtlVector<Vector> &probes, IZip &zip, CUtlVector<dface_t> &faces, int &bound)
{
    const dmodel_t &world = dmodels[0];
    if (count > MAX_MAP_FACES || world.firstface < 0 || world.firstface > count || world.numfaces < 0 ||
        world.numfaces > count-world.firstface) return Fail("invalid cubemap world model face range");
    const int skipFlags = SURF_SKY | SURF_SKY2D | SURF_WARP | SURF_TRANS | SURF_NODRAW | SURF_HINT | SURF_SKIP | SURF_TRIGGER | SURF_HITBOX;
    static_assert(MAX_MAP_TEXINFO <= SHRT_MAX+1,"texinfo must fit in a dface_t");
    for (int f = world.firstface; f < world.firstface+world.numfaces; ++f)
    {
        const dface_t &face = source[f];
        if (face.texinfo < 0) continue;
        if (face.texinfo >= texinfo.Count()) return Fail("invalid world face texinfo for cubemap binding");
        const texinfo_t &info = texinfo[face.texinfo];
        if (info.flags & skipFlags) continue;
        if (!materials.IsValidIndex(info.texdata)) return Fail("invalid world face texdata for cubemap binding");
        const char *material = materials[info.texdata];
        if (!material) continue;
        const int probe = ClosestCubemap(face,probes);
        if (probe < 0) return Fail("invalid world face winding for cubemap binding");
        const int key = face.texinfo*MAX_MAP_CUBEMAPSAMPLES+probe;
        const int found = infoClones.Find(key);
        int index;
        if (found != infoClones.InvalidIndex())
            index = infoClones[found];
        else
        {
            if (texinfo.Count()+infos.Count() >= MAX_MAP_TEXINFO)
                return Fail("cubemap clones exceed BSP texinfo limit; narrow the material set with -restir_cubemap_materials or -restir_cubemap_exclude");
            texinfo_t clone = info;
            clone.texdata = CloneTexture(info.texdata,probe,map,material,zip);
            if (clone.texdata < 0) return false;
            index = texinfo.Count()+infos.AddToTail(clone);
            infoClones.Insert(key,index);
        }
        if (!faces.Count())
        {
            faces.SetCount(count);
            memcpy(faces.Base(),source,count*sizeof(*source));
        }
        faces[f].texinfo = short(index);
        ++bound;
    }
    return true;
}

bool CubemapOverrides::Build(const ReSTIROptions &options, IZip &zip)
{
    if (!g_nCubemapSamples)
    {
        Msg("Hlight: no authored cubemap samples; no world material bindings generated\n");
        return true;
    }
    if (g_nCubemapSamples < 0 || g_nCubemapSamples > MAX_MAP_CUBEMAPSAMPLES || nummodels <= 0 ||
        numtexdata < 0 || numtexdata > MAX_MAP_TEXDATA || texinfo.Count() > MAX_MAP_TEXINFO ||
        g_TexDataStringTable.Count() > MAX_MAP_TEXDATA_STRING_TABLE || g_TexDataStringData.Count() > MAX_MAP_TEXDATA_STRING_DATA)
        return Fail("invalid BSP table sizes for cubemap binding");
    const bool restrictMaterials = options.cubemapMaterials.Count() != 0;
    CUtlDict<int> eligibility(k_eDictCompareTypeFilenames); // -1 unchecked, 0 excluded/ineligible, 1 eligible
    for (const CUtlString &material : options.cubemapMaterials)
        if (!eligibility.HasElement(material.String())) eligibility.Insert(material.String(),-1);
    for (const CUtlString &material : options.cubemapExclude)
    {
        const int index = eligibility.Find(material.String());
        if (index == eligibility.InvalidIndex()) eligibility.Insert(material.String(),0);
        else eligibility[index] = 0;
    }
    CUtlVector<const char *> materials; materials.SetCount(numtexdata);
    for (int i = 0; i < numtexdata; ++i)
    {
        materials[i] = nullptr;
        const int id = dtexdata[i].nameStringTableID;
        if (!g_TexDataStringTable.IsValidIndex(id) || !g_TexDataStringData.IsValidIndex(g_TexDataStringTable[id]))
            return Fail("invalid BSP texture string offset for cubemap binding");
        // The loader checks that the string data lump ends with NUL.
        const char *name = g_TexDataStringData.Base()+g_TexDataStringTable[id];
        int match = eligibility.Find(name);
        if (match == eligibility.InvalidIndex())
        {
            if (restrictMaterials) continue;
            match = eligibility.Insert(name,-1);
        }
        if (eligibility[match] < 0) eligibility[match] = ReSTIR_CanBindMaterialCubemap(name) ? 1 : 0;
        if (eligibility[match]) materials[i] = name;
    }
    char map[MAX_PATH]; V_FileBase(options.mapPath.String(),map,sizeof(map)); V_strlower(map);
    CUtlVector<Vector> probes; probes.SetCount(g_nCubemapSamples);
    for (int i = 0; i < probes.Count(); ++i)
    {
        const int *origin = g_CubemapSamples[i].origin;
        probes[i].Init(float(origin[0]),float(origin[1]),float(origin[2]));
    }
    int hdrBound = 0, ldrBound = 0;
    // dfaces_hdr already holds the loaded LDR stand-in when the input is LDR-only.
    if (!BindFaces(dfaces_hdr,numfaces_hdr,map,materials,probes,zip,hdrFaces,hdrBound)) return false;
    // Reuse the binding only for byte-identical face arrays; never assume LDR indices match.
    const bool identicalFaces = numfaces > 0 && numfaces == numfaces_hdr &&
        !memcmp(dfaces,dfaces_hdr,numfaces*sizeof(dface_t));
    if (identicalFaces) ldrBound = hdrBound;
    else if (numfaces && !BindFaces(dfaces,numfaces,map,materials,probes,zip,ldrFaces,ldrBound)) return false;
    Msg("Hlight: cubemaps bound %d HDR faces and %d LDR faces (%d material patches)\n",hdrBound,ldrBound,textures.Count());
    if (!textures.Count()) return true;
    AppendLump(LUMP_TEXDATA,dtexdata,numtexdata,textures);
    AppendLump(LUMP_TEXINFO,texinfo.Base(),texinfo.Count(),infos);
    if (numfaces) FaceLump(LUMP_FACES,dfaces,numfaces,identicalFaces ? hdrFaces : ldrFaces);
    AppendLump(LUMP_TEXDATA_STRING_DATA,g_TexDataStringData.Base(),g_TexDataStringData.Count(),strings);
    AppendLump(LUMP_TEXDATA_STRING_TABLE,g_TexDataStringTable.Base(),g_TexDataStringTable.Count(),offsets);
    FaceLump(LUMP_FACES_HDR,dfaces_hdr,numfaces_hdr,hdrFaces);
    return true;
}
static bool WriteLightFile(const ReSTIROptions &options, const char *path, const CUtlVector<byte> &manifest,
    const CUtlVector<byte> &asset, const char *probePath, const CUtlVector<byte> &probes, const CUtlVector<byte> &hspotBytes)
{
    IZip *zip = IZip::CreateZip(NULL,true);
    CubemapOverrides overrides;
    if (!overrides.Build(options,*zip))
    {
        IZip::ReleaseZip(zip);
        return false;
    }
    zip->AddBufferToZip(s_AssetPath,const_cast<byte *>(asset.Base()),asset.Count(),false,IZip::eCompressionType_LZMA);
    if ( hspotBytes.Count() )
    {
        // Stored, not LZMA: the client reads this small member directly from the pak.
        char hspotPath[256]; V_strncpy( hspotPath, s_AssetPath, sizeof(hspotPath) );
        V_StripExtension( hspotPath, hspotPath, sizeof(hspotPath) );
        V_strncat( hspotPath, ".hspot", sizeof(hspotPath), COPY_ALL_CHARACTERS );
        zip->AddBufferToZip( hspotPath, const_cast<byte *>(hspotBytes.Base()), hspotBytes.Count(), false, IZip::eCompressionType_None );
    }
    zip->AddBufferToZip(probePath,const_cast<byte *>(probes.Base()),probes.Count(),false,IZip::eCompressionType_LZMA);
    dheader_t header; memset(&header,0,sizeof(header));
    header.ident = IDBSPHEADER; header.version = 20; header.mapRevision = g_MapRevision;
    const uint32 flags = LVLFLAGS_RUNTIME_SHADOWMAP_DIRECT_HDR;
    const int count = overrides.directory.count ? 2 : 1;
    const int gameDirectoryBytes = sizeof(count)+count*sizeof(dgamelump_t);
    const int cuboBytes = count == 2 ? sizeof(overrides.directory) : 0;
    header.lumps[LUMP_MAP_FLAGS].fileofs = sizeof(header); header.lumps[LUMP_MAP_FLAGS].filelen = sizeof(flags);
    int64 cursor = sizeof(header)+sizeof(flags);
    for (uint32 i = 0; i < overrides.directory.count; ++i)
    {
        const auto &record = overrides.directory.lumps[i];
        lump_t &lump = header.lumps[record.id];
        cursor = (cursor+3)&~int64(3);
        lump.fileofs = int(cursor); lump.filelen = record.bytes; lump.version = record.version;
        cursor += record.bytes;
    }
    const int64 gameStart = (cursor+3)&~int64(3);
    const int64 gameBytes = int64(gameDirectoryBytes)+manifest.Count()+cuboBytes;
    const int64 pakOffset = (gameStart+gameBytes+3)&~int64(3);
    // This new ZIP is unaligned, so EstimateSize is exact. Stream the terminal
    // pak rather than allocating another buffer for all compressed members.
    const uint32 pakBytes = zip->EstimateSize();
    const int64 fileBytes = pakOffset+pakBytes;
    if (fileBytes > INT_MAX)
    {
        IZip::ReleaseZip(zip);
        return FailSize(".light container",uint64(fileBytes));
    }
    header.lumps[LUMP_GAME_LUMP].fileofs = int(gameStart); header.lumps[LUMP_GAME_LUMP].filelen = int(gameBytes);
    header.lumps[LUMP_PAKFILE].fileofs = int(pakOffset); header.lumps[LUMP_PAKFILE].filelen = int(pakBytes);
    dgamelump_t entries[2] = {};
    entries[0].id = GAMELUMP_RESTIR_SHADOWMAPS; entries[0].version = (unsigned short)hlight::kManifestVersion;
    entries[0].fileofs = int(gameStart)+gameDirectoryBytes; entries[0].filelen = manifest.Count();
    if (cuboBytes)
    {
        entries[1].id = cubemap_override::kGameLump; entries[1].version = cubemap_override::kVersion;
        entries[1].fileofs = entries[0].fileofs+entries[0].filelen; entries[1].filelen = cuboBytes;
    }
    char temporary[MAX_PATH*2]; V_snprintf(temporary,sizeof(temporary),"%s.restir.tmp",path);
    FILE *file = fopen(temporary,"wb");
    if (!file)
    {
        IZip::ReleaseZip(zip);
        return Fail("cannot create the temporary .light file");
    }
    const uint32 zero = 0;
    bool written = fwrite(&header,sizeof(header),1,file) == 1 && fwrite(&flags,sizeof(flags),1,file) == 1;
    cursor = sizeof(header)+sizeof(flags);
    for (uint32 i = 0; written && i < overrides.directory.count; ++i)
    {
        const auto &lump = header.lumps[overrides.directory.lumps[i].id];
        const auto &data = overrides.payloads[i];
        const int pad = int(lump.fileofs-cursor);
        written = (!pad || fwrite(&zero,pad,1,file) == 1) && fwrite(data.head,data.headBytes,1,file) == 1 &&
            (!data.tailBytes || fwrite(data.tail,data.tailBytes,1,file) == 1);
        cursor = int64(lump.fileofs)+lump.filelen;
    }
    const int gamePadding = int(gameStart-cursor), pakPadding = int(pakOffset-gameStart-gameBytes);
    written = written && (!gamePadding || fwrite(&zero,gamePadding,1,file) == 1) &&
        fwrite(&count,sizeof(count),1,file) == 1 && fwrite(entries,sizeof(dgamelump_t),count,file) == count &&
        fwrite(manifest.Base(),manifest.Count(),1,file) == 1 &&
        (!cuboBytes || fwrite(&overrides.directory,cuboBytes,1,file) == 1) &&
        (!pakPadding || fwrite(&zero,pakPadding,1,file) == 1);
    if (written)
    {
        zip->SaveToDisk(file);
        written = !ferror(file) && ftell(file) == fileBytes;
    }
    IZip::ReleaseZip(zip);
    written = !fclose(file) && written;
    if (!written || !MoveFileExA(temporary,path,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileA(temporary);
        return Fail("cannot write the .light file");
    }
    Msg("Hlight: wrote %s (%s %d bytes, %s %d bytes, rshd v%u %d bytes, file %lld bytes)\n",path,s_AssetPath,asset.Count(),
        probePath,probes.Count(),hlight::kManifestVersion,manifest.Count(),(long long)fileBytes);
    return true;
}
}
bool ReSTIR_BakedLocalDirectFace(const ReSTIRScene &scene, const ReSTIRLightmapResult &result,
    const ReSTIRGpuFace &face, int styles[MAXLIGHTMAPS], int &styleCount, CUtlVector<Vector> &values)
{
    FaceDirectStorage direct;
    if (!BuildFaceDirect(scene,result,face,direct)) return false;
    styleCount = direct.count;
    for (int i = 0; i < direct.count; ++i) styles[i] = direct.styles[i];
    values.Swap(direct.values);
    return true;
}

bool ReSTIR_PrepareShadowMapStorage(const ReSTIROptions &options)
{
    s_Prepared = false; s_Density = 0; memset(s_AssetPath,0,sizeof(s_AssetPath));
    s_Storage.Clear(); s_InputWorldlights.Purge(); s_InputWorldlightsCRC32 = 0; s_SunScale = options.sunScale;
    // Enhanced lighting lives only in <map>.light; a BSP rewritten by an older vrad_restir is not a valid input.
    if (g_GameLumps.GetGameLumpHandle(GAMELUMP_RESTIR_SHADOWMAPS) != g_GameLumps.InvalidGameLump() ||
        (g_LevelFlags & (LVLFLAGS_RUNTIME_SHADOWMAP_DIRECT_HDR|LVLFLAGS_RUNTIME_SHADOWMAP_DIRECT_NONHDR)))
        return Fail("the input BSP carries an in-BSP enhanced bake of an older vrad_restir; bake from the original BSP");
    if (options.shadowMaps)
    {
        CUtlVector<byte> raw;
        if (!ReadEngineLump(options.mapPath.String(),LUMP_WORLDLIGHTS_HDR,raw)) return false;
        const int recordBytes = raw.Count() == numworldlightsHDR*int(BSP21_WORLDLIGHT_BYTES) ? int(BSP21_WORLDLIGHT_BYTES) : int(sizeof(dworldlight_t));
        if (raw.Count() != numworldlightsHDR*recordBytes) return Fail("loaded HDR worldlights do not match the BSP lump");
        s_InputWorldlights.CopyArray(dworldlightsHDR,numworldlightsHDR);
        s_InputWorldlightsCRC32 = ShadowMap_CRC32(raw.Base(),raw.Count());
        s_Density = options.highresDensity;
    }
    s_Prepared = true; return true;
}

bool ReSTIR_InvalidateShadowMapTopology(const ReSTIROptions &options)
{
    (void)options;
    if (!s_Prepared) return Fail("storage not prepared before topology change");
    s_Storage.Clear(); return true;
}

bool ReSTIR_StageReceiverPakFile(const char *name, const void *data, int bytes, bool compress)
{
    if (!data || bytes <= 0 || bytes == INT_MAX) return Fail("invalid staged pak member");
    AddBufferToPak(GetPakFile(),name,const_cast<void *>(data),bytes,false,compress ? IZip::eCompressionType_LZMA : IZip::eCompressionType_None);
    CUtlBuffer copied;
    copied.EnsureCapacity(bytes); // CUtlBuffer adds a terminator; bypass geometric growth.
    if (!ReadFileFromPak(GetPakFile(),name,false,copied) || copied.TellPut() != bytes || memcmp(data,copied.Base(),bytes))
        return Fail("staged pak member failed lossless readback");
    return true;
}

bool ReSTIR_CaptureHighres(const ReSTIROptions &options, const ReSTIRScene &scene, const ReSTIRLightmapResult &result,
    ReSTIRHighresColorFn color, void *context)
{
    if (!s_Prepared) return Fail("capture without prepared storage");
    if (!options.shadowMaps)
    {
        s_Storage.Clear();
        return true;
    }
    // The gather stage has already captured the probes. Receiver capture
    // replaces only RGB/visibility storage, not the ambient grid.
    ModeStorage &m = s_Storage; m.Clear(true); m.active = true; m.lights.AddVectorToTail(scene.shadowLights);
    const int faceCount = numfaces_hdr;
    if (nummodels <= 0 || nummodels > MAX_MAP_MODELS || faceCount <= 0 || faceCount > MAX_MAP_FACES ||
        g_pFaces != dfaces_hdr || scene.dfaceToFace.Count() != faceCount || !color) return Fail("invalid model/face capture domain");
    m.faces.SetCount(faceCount); m.models.SetCount(nummodels);
    int next = 0;
    for (int i = 0; i < nummodels; ++i)
    {
        const dmodel_t &model = dmodels[i]; hlight::ModelDisk &out = m.models[i]; memset(&out,0,sizeof(out));
        if (model.firstface != next || model.numfaces < 0 || (int64)next+model.numfaces > faceCount) return Fail("nonpartitioning BSP model face ranges");
        out.modelIndex = i; out.firstFace = next; out.faceCount = model.numfaces;
        // This is the exact forward transform used to construct the bake scene,
        // not a guess from renderer geometry or the BSP model's auxiliary origin.
        Vector bakedOrigin;
        ReSTIR_SceneFaceOrigin(i, bakedOrigin);
        if (!bakedOrigin.IsValid()) return Fail("nonfinite baked model origin");
        out.flags = hlight::kModelBakedPoseKnown;
        out.bakedModelToWorld[0] = out.bakedModelToWorld[5] = out.bakedModelToWorld[10] = 1;
        out.bakedModelToWorld[3] = bakedOrigin.x; out.bakedModelToWorld[7] = bakedOrigin.y; out.bakedModelToWorld[11] = bakedOrigin.z;
        next += model.numfaces;
    }
    if (next != faceCount) return Fail("BSP models do not cover the face domain");
    const bool sun = m.lights.Count() && m.lights[0].light.type == emit_skylight;
    if (sun && result.sunVisibility.Count() != scene.luxels.Count()) return Fail("sun visibility does not cover the dense geometric grid");
    if (!sun && result.sunVisibility.Count()) return Fail("unexpected sun visibility without selected sun");
    m.visibility.sunLightIndex = sun ? 0 : -1;
    uint32 pageSide = hlight::kDefaultPageSize;
    for (int i = 0; i < scene.faces.Count(); ++i)
    {
        const ReSTIRGpuFace &f = scene.faces[i];
        while (pageSide < uint32(f.luxelW+2) || pageSide < uint32(f.luxelH+2)) pageSide *= 2;
        if (pageSide > hlight::kMaxPageSize) return Fail("requested dense tile exceeds maximum supported page");
    }
    struct Shelf
    {
        uint32 x = 0, y = 0, rowHeight = 0;
        int page = -1;
    };
    Shelf shelves[2];
    CUtlVector<hlight::TileDisk> directionalTiles;
    CUtlVector<hlight::PageDisk> directionalPages;
    int owner = 0;
    for (int i = 0; i < faceCount; ++i)
    {
        const dface_t &native = g_pFaces[i]; hlight::FaceDisk &out = m.faces[i]; memset(&out,0,sizeof(out));
        while (owner+1 < nummodels && i >= dmodels[owner].firstface+dmodels[owner].numfaces) ++owner;
        out.faceOrdinal = i; out.modelIndex = owner;
        for (int axis = 0; axis < 2; ++axis)
        {
            out.nativeMins[axis] = native.m_LightmapTextureMinsInLuxels[axis];
            // Native unlit faces can carry -1 extents; canonicalize to zero
            // only for these nonparticipating records, never for a lit face.
            out.nativeExtents[axis] = MAX(0,native.m_LightmapTextureSizeInLuxels[axis]);
        }
        out.highWidth = out.nativeExtents[0]*s_Density+1; out.highHeight = out.nativeExtents[1]*s_Density+1;
        for (int s = 0; s < 4; ++s) out.styles[s] = 255;
        for (int t = 0; t < 16; ++t) out.tiles[t] = hlight::kMissing;
        const int sf = scene.dfaceToFace[i]; if (sf < 0) continue;
        if (sf >= scene.faces.Count()) return Fail("invalid dense dface mapping");
        const ReSTIRGpuFace &f = scene.faces[sf];
        if (f.dface != i || f.numStyles < 1 || f.numStyles > RESTIR_MAX_FACE_STYLES || f.styles[0] != 0 ||
            f.numChannels != hlight::kPlaneSlots || out.highWidth != uint32(f.luxelW) || out.highHeight != uint32(f.luxelH))
            return Fail("dense face style/plane/grid mismatch");
        const int64 luxels = (int64)f.luxelW*f.luxelH;
        if (f.firstOutput < 0 || f.firstLuxel < 0 || (int64)f.firstOutput+luxels*f.numStyles*f.numChannels > result.radiance.Count() ||
            (int64)f.firstLuxel+luxels > result.luxelValid.Count() ||
            (int64)f.firstLuxel+luxels > scene.luxels.Count()) return Fail("dense result range mismatch");
        FaceDirectStorage direct;
        if (!BuildFaceDirect(scene,result,f,direct)) return false;
        if (direct.unbaked.Count())
        {
            if (uint64(m.unbakedLightIndices.Count())+direct.unbaked.Count() > hlight::kMaxFileBytes/sizeof(uint32))
                return Fail("unbaked local list exceeds signed file limit");
            hlight::UnbakedFaceDisk fallback = {uint32(i),uint32(m.unbakedLightIndices.Count()),uint32(direct.unbaked.Count())};
            m.unbakedFaces.AddToTail(fallback);
            m.unbakedLightIndices.AddMultipleToTail(direct.unbaked.Count(),direct.unbaked.Base());
        }
        const int receiverCount = direct.count;
        out.flags = hlight::kFaceHasLighting | hlight::kFaceHasBakedLocalDirect | hlight::kFaceBumped |
            (f.flags & RESTIR_FACE_DISP ? hlight::kFaceDisplacement : 0) | (sun ? hlight::kFaceHasSun : 0);
        out.styleCount = receiverCount;
        for (int receiverSlot = 0; receiverSlot < receiverCount; ++receiverSlot)
        {
            const int s = direct.sourceSlots[receiverSlot];
            const int style = direct.styles[receiverSlot];
            out.styles[receiverSlot] = style;
            for (int p = 0; p < f.numChannels; ++p)
            {
                const bool packed = p && !(texinfo[native.texinfo].flags & SURF_BUMPLIGHT);
                const uint32 format = packed ? hlight::kR11G11B10Float : hlight::kRGBA16Float;
                const uint32 pixelBytes = hlight::PagePixelBytes(format);
                const uint64 pageBytes = uint64(pageSide)*pageSide*pixelBytes;
                auto &pixels = packed ? m.directionalPixels : m.pixels;
                auto &pages = packed ? directionalPages : m.pages;
                auto &tiles = packed ? directionalTiles : m.tiles;
                auto &shelf = shelves[packed];
                uint32 &x = shelf.x, &y = shelf.y, &rowHeight = shelf.rowHeight;
                int &page = shelf.page;
                const uint32 w = f.luxelW+2, h = f.luxelH+2;
                if (x+w > pageSide) { x = 0; y += rowHeight; rowHeight = 0; }
                if (page < 0 || y+h > pageSide)
                {
                    const uint64 total = uint64(m.pixels.Count())+m.directionalPixels.Count()+pageBytes;
                    if (total > hlight::kMaxFileBytes) return FailSize("dense page payload",total);
                    if (!ReSTIR_EnsureByteCapacity(pixels,uint64(pixels.Count())+pageBytes)) return Fail("dense pixel byte capacity exceeds signed limit");
                    hlight::PageDisk record; memset(&record,0,sizeof(record));
                    record.width = record.height = pageSide; record.format = format;
                    record.firstTile = tiles.Count(); record.pixelsOffset = pixels.Count(); record.pixelsBytes = pageBytes;
                    const int old = pixels.Count(); pixels.SetCount(old+(int)pageBytes); memset(pixels.Base()+old,0,(size_t)pageBytes);
                    page = pages.AddToTail(record); x = y = rowHeight = 0;
                }
                hlight::TileDisk tile = {uint32(i),uint32(receiverSlot),uint32(p),uint32(page),x+1,y+1,uint32(f.luxelW),uint32(f.luxelH)};
                const int tileIndex = tiles.AddToTail(tile);
                if (!packed) out.tiles[receiverSlot*4+p] = tileIndex;
                ++pages[page].tileCount;
                byte *pagePixels = pixels.Base()+pages[page].pixelsOffset;
                for (uint32 yy = 1; yy < h-1; ++yy)
                for (uint32 xx = 1; xx < w-1; ++xx)
                {
                    const int local = int(yy-1)*f.luxelW + int(xx-1);
                    Vector rgb = vec3_origin;
                    if (s >= 0 && scene.IsReceiverStyle(style))
                    {
                        rgb = result.radiance[f.firstOutput+(s*f.numChannels+p)*(int)luxels+local];
                        if (!rgb.IsValid() || rgb.x < 0 || rgb.y < 0 || rgb.z < 0) return Fail("nonfinite/negative dense transport RGB");
                        rgb = color(context,sf,local,p,rgb);
                    }
                    rgb = (rgb+direct.values[(receiverSlot*f.numChannels+p)*(int)luxels+local])/255.0f;
                    const float alpha = receiverSlot == 0 && p == 0 ? (sun ? result.sunVisibility[f.firstLuxel+local] : 1.0f) : 0.0f;
                    byte *dest = pagePixels+(uint64(y+yy)*pageSide+x+xx)*pixelBytes;
                    if (packed && rgb.IsValid() && rgb.x >= 0 && rgb.y >= 0 && rgb.z >= 0 &&
                        rgb.x <= 65024.0f && rgb.y <= 65024.0f && rgb.z <= 64512.0f)
                    {
                        DirectX::PackedVector::XMFLOAT3PK value;
                        DirectX::PackedVector::XMStoreFloat3PK(&value,DirectX::XMVectorSet(rgb.x,rgb.y,rgb.z,0));
                        memcpy(dest,&value,sizeof(value));
                        continue;
                    }
                    uint16 *rgba = reinterpret_cast<uint16 *>(dest);
                    if (packed || alpha < 0 || alpha > 1 || !Half(rgb.x,rgba[0]) || !Half(rgb.y,rgba[1]) || !Half(rgb.z,rgba[2]) || !Half(alpha,rgba[3]))
                    {
                        Warning("Hlight: face=%d style=%d plane=%d dense=(%d,%d) RGBA=(%g,%g,%g,%g) is not representable\n",
                            i,style,p,local%f.luxelW,local/f.luxelW,rgb.x,rgb.y,rgb.z,alpha);
                        return false;
                    }
                }
                for (uint32 yy = 1; yy < h-1; ++yy)
                {
                    byte *row = pagePixels+(uint64(y+yy)*pageSide+x)*pixelBytes;
                    memcpy(row,row+pixelBytes,pixelBytes);
                    memcpy(row+(w-1)*pixelBytes,row+(w-2)*pixelBytes,pixelBytes);
                }
                const uint64 pitch = uint64(pageSide)*pixelBytes;
                byte *top = pagePixels+uint64(y)*pitch+x*pixelBytes;
                memcpy(top,top+pitch,w*pixelBytes);
                memcpy(top+(h-1)*pitch,top+(h-2)*pitch,w*pixelBytes);
                x += w; rowHeight = MAX(rowHeight,h);
            }
        }
    }
    const uint32 firstDirectionalPage = m.pages.Count(), firstDirectionalTile = m.tiles.Count();
    for (int p = 0; p < directionalPages.Count(); ++p)
    {
        auto &page = directionalPages[p];
        page.firstTile += firstDirectionalTile;
        m.pages.AddToTail(page);
    }
    for (int t = 0; t < directionalTiles.Count(); ++t)
    {
        auto &tile = directionalTiles[t];
        tile.page += firstDirectionalPage;
        m.faces[tile.faceOrdinal].tiles[tile.styleSlot*4+tile.plane] = m.tiles.AddToTail(tile);
    }
    m.record.faceCount = m.faces.Count(); m.record.modelCount = m.models.Count();
    m.record.tileCount = m.tiles.Count(); m.record.pageCount = m.pages.Count(); m.record.identityCount = 14;
    if (!CaptureWorldVisibility(m,scene,result)) return false;
    Msg("Hlight: baked local direct fallback faces=%d faceLights=%d\n",m.unbakedFaces.Count(),m.unbakedLightIndices.Count());
    if (!s_AssetPath[0])
    {
        char basename[256]; V_FileBase(options.mapPath.String(),basename,sizeof(basename)); V_strlower(basename);
        if (!basename[0] || strlen(basename)+13 > sizeof(s_AssetPath)) return Fail("map basename cannot fit the manifest asset path");
        V_snprintf(s_AssetPath,sizeof(s_AssetPath),"maps/%s.hlight",basename);
    }
    Msg("Hlight: density=%u independent cells=%d grid samples=%d styles/planes=%d pages=%d page-side=%u GPU/pixel-bytes=%d\n",
        s_Density,scene.samples.Count(),scene.luxels.Count(),m.tiles.Count(),m.pages.Count(),pageSide,m.pixels.Count()+m.directionalPixels.Count());
    return true;
}

bool ReSTIR_CaptureAmbientProbes(const ReSTIROptions &options, const ReSTIRScene &scene, CReSTIRVulkanDevice &device)
{
    if (!options.shadowMaps) return true;
    if (!s_Prepared) return Fail("probe capture without prepared storage");
    if (!ReSTIR_BuildAmbientProbeGrid(options,scene,device,s_Storage.probes)) return false;
    s_Storage.probesCaptured = true; return true;
}

namespace
{
// Bake-time replacement of fake spotlight beams (point_spotlight / beam_spotlight) by volumetric light_spots.
// The runtime only applies these records; it never matches geometry itself.
const int kBeamAxialSamples = 8, kBeamLateralSamples = 5, kBeamSamples = kBeamAxialSamples*kBeamLateralSamples;
const float kBeamPairMinScore = 0.5f;		// majority of the beam volume lit by this light
const float kBeamPairMinColorCos = 0.9f;	// ~25 degrees in RGB: warm vs neutral white pass, red/blue vs white fail
const float kBeamPrefilterReach = 64.0f;	// plus the beam width, beam origin to light origin
const float kBeamPrefilterSlack = 10.0f;	// degrees beyond the light cone + beam half-spread
const float kBeamPairMaxOffset = 8.0f;		// no detached shaft even if the cones overlap downstream
const float kBeamPairMinAxisCos = 0.93969262f; // cos(20 degrees)

struct BeamSource
{
    uint32 classname;
    Vector origin, axis, color; float width, length;
    bool rotates;	// beam_spotlight with a rotation speed: never holds its authored axis long enough to pair
};
enum BeamReject { kRejectNoCandidate, kRejectRotating, kRejectColor, kRejectOffset, kRejectOverlap, kRejectCount };

// Light reach at distance d: VRAD's quintic fade/cap and radius cutoff, else attenuation relative to 32 units.
bool LightReaches(const ShadowMapLightDisk &disk, float d)
{
    const dworldlight_t &l = disk.light;
    if (disk.capDist > 0 && d > disk.capDist) return false;
    if (disk.endFade > 0 && d >= disk.endFade) return false;
    if (l.radius > 0 && d > l.radius) return false;
    const float reference = l.constant_attn + l.linear_attn*32.0f + l.quadratic_attn*32.0f*32.0f;
    const float at = l.constant_attn + l.linear_attn*d + l.quadratic_attn*d*d;
    return reference > 0 && at > 0 && reference/at >= 0.02f;
}

float ColorCos(const Vector &a, const Vector &b)
{
    const float la = a.Length(), lb = b.Length();
    return la > 0 && lb > 0 ? DotProduct(a,b)/(la*lb) : 1.0f;
}

void BeamSample(const BeamSource &beam, float extent, int s, Vector &out)
{
    Vector u, v; VectorVectors(beam.axis,u,v);
    const int axial = s / kBeamLateralSamples, lateral = s % kBeamLateralSamples;
    const float r = 0.35f*beam.width;	// inside the beam's half width
    static const float ox[kBeamLateralSamples] = {0,1,-1,0,0}, oy[kBeamLateralSamples] = {0,0,0,1,-1};
    out = beam.origin + beam.axis*((axial+0.5f)/kBeamAxialSamples*extent) + u*(ox[lateral]*r) + v*(oy[lateral]*r);
}
// True when some entity output ("target,input,param,delay,refire", comma or ESC separated) sends input to targetname.
bool EntityInputTargeted(const char *targetname, const char *input)
{
    if (!*targetname) return false;
    const int nameLength = V_strlen(targetname), inputLength = V_strlen(input);
    for (int ei = 0; ei < num_entities; ++ei)
        for (epair_t *ep = entities[ei].epairs; ep; ep = ep->next)
        {
            const char *value = ep->value;
            if (V_strnicmp(value,targetname,nameLength) || (value[nameLength] != ',' && value[nameLength] != '\x1b')) continue;
            const char *in = value + nameLength + 1;
            if (!V_strnicmp(in,input,inputLength) && (in[inputLength] == ',' || in[inputLength] == '\x1b')) return true;
        }
    return false;
}
}

bool ReSTIR_CaptureSpotlightPairs(const ReSTIROptions &options, const ReSTIRScene &scene, CReSTIRVulkanDevice &device)
{
    if (!options.shadowMaps) return true;
    ModeStorage &m = s_Storage;
    if (!s_Prepared || !m.active) return Fail("spotlight pairing without captured lighting");
    const int lightCount = scene.shadowLights.Count();
    // Candidate lights: selected light_spots without an explicit `_volumetric 0` (explicit 1 is applied by the runtime itself).
    CUtlVector<unsigned char> eligible; eligible.SetCount(lightCount);
    for (int li = 0; li < lightCount; ++li)
    {
        const ShadowMapLightDisk &disk = scene.shadowLights[li];
        eligible[li] = 0;
        if (disk.light.type != emit_spotlight || disk.sourceEntity < 0 || disk.sourceEntity >= num_entities) continue;
        entity_t &source = entities[disk.sourceEntity];
        const char *explicitVolume = ValueForKey(&source,"_volumetric");
        eligible[li] = !Q_stricmp(ValueForKey(&source,"classname"),"light_spot") && (!*explicitVolume || atoi(explicitVolume) != 0);
    }

    CUtlVector<BeamSource> beams;
    for (int ei = 0; ei < num_entities; ++ei)
    {
        entity_t &entity = entities[ei];
        const char *classname = ValueForKey(&entity,"classname");
        const bool point = !Q_stricmp(classname,"point_spotlight"), volume = !Q_stricmp(classname,"beam_spotlight");
        if (!point && !volume) continue;
        BeamSource &beam = beams[beams.AddToTail()];
        beam.classname = point ? hspot::kPointSpotlight : hspot::kBeamSpotlight;
        GetVectorForKey(&entity,"origin",beam.origin);
        Vector angles; GetVectorForKey(&entity,"angles",angles);
        AngleVectors(QAngle(angles.x,angles.y,angles.z),&beam.axis);
        beam.width = *ValueForKey(&entity,"SpotlightWidth") ? FloatForKey(&entity,"SpotlightWidth") : 50.0f;
        beam.length = *ValueForKey(&entity,"SpotlightLength") ? FloatForKey(&entity,"SpotlightLength") : 500.0f;
        beam.color.Init(255,255,255);
        if (*ValueForKey(&entity,"rendercolor")) GetVectorForKey(&entity,"rendercolor",beam.color);
        // Toggled and parented beams need no special case: the runtime pairs a beam only while it is live at its
        // authored pose, and suppresses it only while the light's volume draws (a switched-off light keeps the beam).
        // A beam_spotlight rotates when it has a speed and either starts rotating (spawnflag 4) or receives Start.
        beam.rotates = volume && FloatForKey(&entity,"maxspeed") != 0.0f &&
            ( (IntForKey(&entity,"spawnflags") & 4) || EntityInputTargeted(ValueForKey(&entity,"targetname"),"Start") );
        if (beam.width <= 0 || beam.length <= 0) beams.Remove(beams.Count()-1);
    }

    // Beam extents: the authored length, cut where the beam enters solid geometry (skipping the lamp housing).
    CUtlVector<ReSTIRGpuRay> rays; CUtlVector<ReSTIRGpuHit> hits;
    rays.SetCount(beams.Count());
    for (int b = 0; b < beams.Count(); ++b)
    {
        const BeamSource &beam = beams[b]; ReSTIRGpuRay &ray = rays[b];
        const float skip = MIN(8.0f,0.5f*beam.length);
        ray.origin[0] = beam.origin.x; ray.origin[1] = beam.origin.y; ray.origin[2] = beam.origin.z; ray.origin[3] = skip/beam.length;
        ray.direction[0] = beam.axis.x*beam.length; ray.direction[1] = beam.axis.y*beam.length; ray.direction[2] = beam.axis.z*beam.length; ray.direction[3] = 1.0f;
    }
    CUtlVector<float> extent; extent.SetCount(beams.Count());
    if (rays.Count() && (!device.TraceRays(rays,RESTIR_RAY_MASK_SHADOW,hits) || hits.Count() != rays.Count())) return Fail("beam extent trace failed");
    for (int b = 0; b < beams.Count(); ++b)
        extent[b] = MAX(16.0f, hits[b].t >= 0 ? hits[b].t*beams[b].length : beams[b].length);

    // Candidates: generous prefilter, then colour, then the traced volume overlap score.
    struct Candidate { int beam, light, firstRay; };
    CUtlVector<Candidate> candidates; CUtlVector<int> reject; reject.SetCount(beams.Count());
    CUtlVector<int> closestOffsetReject; closestOffsetReject.SetCount(beams.Count());
    CUtlVector<unsigned char> geometric; rays.RemoveAll();
    for (int b = 0; b < beams.Count(); ++b)
    {
        const BeamSource &beam = beams[b]; reject[b] = beam.rotates ? kRejectRotating : kRejectNoCandidate;
        closestOffsetReject[b] = -1;
        if (beam.rotates) continue;
        const float halfSpread = RAD2DEG(atan2f(0.5f*beam.width,beam.length));
        for (int li = 0; li < lightCount; ++li)
        {
            if (!eligible[li]) continue;
            const ShadowMapLightDisk &disk = scene.shadowLights[li];
            const float reach = kBeamPrefilterReach + beam.width;
            const float offsetSqr = beam.origin.DistToSqr(disk.light.origin);
            if (offsetSqr > reach*reach) continue;
            const float outer = RAD2DEG(acosf(clamp(disk.light.stopdot2,-1.0f,1.0f)));
            const float axisCos = DotProduct(beam.axis,disk.light.normal);
            if (axisCos < cosf(DEG2RAD(MIN(180.0f,outer+halfSpread+kBeamPrefilterSlack)))) continue;
            if (ColorCos(beam.color,disk.light.intensity) < kBeamPairMinColorCos) { reject[b] = MAX(reject[b],int(kRejectColor)); continue; }
            if (offsetSqr > kBeamPairMaxOffset*kBeamPairMaxOffset || axisCos < kBeamPairMinAxisCos)
            {
                const int previous = closestOffsetReject[b];
                if (previous < 0 || offsetSqr < beam.origin.DistToSqr(scene.shadowLights[previous].light.origin))
                    closestOffsetReject[b] = li;
                reject[b] = MAX(reject[b],int(kRejectOffset));
                continue;
            }
            Candidate &c = candidates[candidates.AddToTail()]; c.beam = b; c.light = li; c.firstRay = rays.Count();
            // A sample counts when it lies in the light's outer cone and reach and the light sees it.
            const Vector start = disk.light.origin + disk.light.normal*2.0f;	// leave the lamp housing
            for (int s = 0; s < kBeamSamples; ++s)
            {
                Vector p; BeamSample(beam,extent[b],s,p);
                Vector toSample = p - disk.light.origin; const float d = VectorNormalize(toSample);
                geometric.AddToTail(d > 0 && DotProduct(toSample,disk.light.normal) >= disk.light.stopdot2 && LightReaches(disk,d));
                const Vector delta = p - start; const float length = delta.Length();
                ReSTIRGpuRay &ray = rays[rays.AddToTail()];
                ray.origin[0] = start.x; ray.origin[1] = start.y; ray.origin[2] = start.z; ray.origin[3] = 0.0f;
                ray.direction[0] = delta.x; ray.direction[1] = delta.y; ray.direction[2] = delta.z;
                ray.direction[3] = length > 2.0f ? 1.0f - 2.0f/length : 0.0f;
            }
        }
    }
    if (rays.Count() && (!device.TraceRays(rays,RESTIR_RAY_MASK_SHADOW,hits) || hits.Count() != rays.Count())) return Fail("beam visibility trace failed");

    CUtlVector<hspot::Beam> paired;
    CUtlVector<int> best; best.SetCount(beams.Count()); CUtlVector<float> bestScore; bestScore.SetCount(beams.Count());
    for (int b = 0; b < beams.Count(); ++b) { best[b] = -1; bestScore[b] = 0; }
    for (int c = 0; c < candidates.Count(); ++c)
    {
        const Candidate &cand = candidates[c]; int lit = 0;
        for (int s = 0; s < kBeamSamples; ++s)
            lit += geometric[cand.firstRay+s] && hits[cand.firstRay+s].t < 0;
        const float score = float(lit)/kBeamSamples;
        const BeamSource &beam = beams[cand.beam];
        const bool better = score > bestScore[cand.beam] || ( score == bestScore[cand.beam] && best[cand.beam] >= 0 &&
            beam.origin.DistToSqr(scene.shadowLights[cand.light].light.origin) < beam.origin.DistToSqr(scene.shadowLights[best[cand.beam]].light.origin) );
        if (better) { bestScore[cand.beam] = score; best[cand.beam] = cand.light; }
        reject[cand.beam] = MAX(reject[cand.beam],int(kRejectOverlap));
    }
    int rejected[kRejectCount] = {};
    static const char *const kRejectNames[kRejectCount] = { "no candidate light", "rotates", "colour", "offset/axis", "overlap" };
    for (int b = 0; b < beams.Count(); ++b)
    {
        const BeamSource &beam = beams[b];
        const bool pair = best[b] >= 0 && bestScore[b] >= kBeamPairMinScore;
        Msg("Hspot: %s at (%.0f %.0f %.0f): %s", beam.classname == hspot::kPointSpotlight ? "point_spotlight" : "beam_spotlight",
            beam.origin.x, beam.origin.y, beam.origin.z, pair ? "paired" : kRejectNames[reject[b]]);
        if (best[b] >= 0) Msg(", best light %d score %.2f", best[b], bestScore[b]);
        const int diagnostic = best[b] >= 0 ? best[b] : closestOffsetReject[b];
        if (diagnostic >= 0)
        {
            const dworldlight_t &light = scene.shadowLights[diagnostic].light;
            if (best[b] < 0) Msg(", rejected light %d", diagnostic);
            Msg(", offset %.2f units, angle %.2f degrees", beam.origin.DistTo(light.origin),
                RAD2DEG(acosf(clamp(DotProduct(beam.axis,light.normal),-1.0f,1.0f))));
        }
        Msg("\n");
        if (!pair) { ++rejected[reject[b]]; continue; }
        hspot::Beam record = { beam.classname, uint32(best[b]), { beam.origin.x, beam.origin.y, beam.origin.z }, { beam.axis.x, beam.axis.y, beam.axis.z } };
        paired.AddToTail(record);
    }
    hspot::Header header = { hspot::kMagic, hspot::kVersion, uint32(sizeof(hspot::Header)+paired.Count()*sizeof(hspot::Beam)),
        uint32(lightCount), uint32(paired.Count()) };
    m.hspotBytes.SetCount(header.byteSize);
    memcpy(m.hspotBytes.Base(),&header,sizeof(header));
    memcpy(m.hspotBytes.Base()+sizeof(header),paired.Base(),paired.Count()*sizeof(hspot::Beam));
    Msg("Hspot: %d beams, %d paired; rejected: no candidate %d, rotating %d, colour %d, offset/axis %d, overlap<%.2f %d\n",
        beams.Count(),paired.Count(),rejected[kRejectNoCandidate],rejected[kRejectRotating],rejected[kRejectColor],
        rejected[kRejectOffset],kBeamPairMinScore,rejected[kRejectOverlap]);
    return true;
}

bool ReSTIR_WriteLightSidecar(const ReSTIROptions &options)
{
    ModeStorage &m = s_Storage;
    if (!s_Prepared || !m.active) return Fail("sidecar write without captured lighting");
    FinalIdentities(m);
    if (!CapturePropVisibility(m)) return false;
    hlight::FileHeader header; memset(&header,0,sizeof(header));
    header.magic = hlight::kMagic; header.version = hlight::kVersion; header.headerBytes = sizeof(header);
    header.endian = hlight::kEndian; header.density = s_Density; header.modeCount = 1; header.visibilitySetCount = 1;
    m.visibility.entryCount = m.visibilityEntries.Count();
    m.visibility.payloadBytes = m.visibilityPayload.Count();
    m.visibility.payloadCRC32 = ShadowMap_CRC32(m.visibilityPayload.Base(),m.visibilityPayload.Count());
    m.visibility.faceSupportBytes = m.faceSupport.Count();
    m.visibility.unbakedFaceCount = m.unbakedFaces.Count();
    m.visibility.unbakedLightIndexCount = m.unbakedLightIndices.Count();
    // Reserve the complete canonical file once. Apart from eliminating copies,
    // exact EnsureCapacity bypasses CUtlMemory's signed 1-GiB doubling overflow.
    uint64 fileBytes = sizeof(header);
    const uint64 prefixSections[] = {sizeof(hlight::ModeDisk),
        uint64(m.identities.Count())*sizeof(hlight::LumpIdentity),
        uint64(m.models.Count())*sizeof(hlight::ModelDisk),
        uint64(m.faces.Count())*sizeof(hlight::FaceDisk),
        uint64(m.tiles.Count())*sizeof(hlight::TileDisk),
        uint64(m.pages.Count())*sizeof(hlight::PageDisk)};
    for (int i = 0; i < ARRAYSIZE(prefixSections); ++i)
        fileBytes = ((fileBytes+15)&~uint64(15))+prefixSections[i];
    for (int p = 0; p < m.pages.Count(); ++p)
        fileBytes = ((fileBytes+15)&~uint64(15))+m.pages[p].pixelsBytes;
    const uint64 visibilitySections[] = {sizeof(hlight::VisibilitySetDisk),
        uint64(m.visibilityFaces.Count())*sizeof(hlight::FaceVisibilityDisk),
        uint64(m.visibilityEntries.Count())*sizeof(hlight::VisibilityEntryDisk),
        uint64(m.visibilityProps.Count())*sizeof(hlight::PropVisibilityDisk),
        uint64(m.visibilityMeshes.Count())*sizeof(hlight::PropMeshVisibilityDisk),
        uint64(m.faceSupport.Count()),uint64(m.unbakedFaces.Count())*sizeof(hlight::UnbakedFaceDisk),
        uint64(m.unbakedLightIndices.Count())*sizeof(uint32),uint64(m.visibilityPayload.Count())};
    for (int i = 0; i < ARRAYSIZE(visibilitySections); ++i)
        fileBytes = ((fileBytes+15)&~uint64(15))+visibilitySections[i];
    if (fileBytes > hlight::kMaxFileBytes) return FailSize("asset",fileBytes);
    CUtlVector<byte> file; file.EnsureCapacity(int(fileBytes));
    file.SetCount(sizeof(header)); memset(file.Base(),0,file.Count());
    hlight::ModeDisk record = m.record;
    if (!Append(file,&record,sizeof(record),header.modesOffset) ||
        !Append(file,m.identities.Base(),uint64(m.identities.Count())*sizeof(hlight::LumpIdentity),record.identitiesOffset) ||
        !Append(file,m.models.Base(),uint64(m.models.Count())*sizeof(hlight::ModelDisk),record.modelsOffset) ||
        !Append(file,m.faces.Base(),uint64(m.faces.Count())*sizeof(hlight::FaceDisk),record.facesOffset) ||
        !Append(file,m.tiles.Base(),uint64(m.tiles.Count())*sizeof(hlight::TileDisk),record.tilesOffset) ||
        !Append(file,m.pages.Base(),uint64(m.pages.Count())*sizeof(hlight::PageDisk),record.pagesOffset)) return false;
    for (int p = 0; p < m.pages.Count(); ++p)
    {
        hlight::PageDisk page = m.pages[p];
        const auto &pixels = page.format == hlight::kR11G11B10Float ? m.directionalPixels : m.pixels;
        if (!Append(file,pixels.Base()+page.pixelsOffset,page.pixelsBytes,page.pixelsOffset)) return false;
        memcpy(file.Base()+record.pagesOffset+p*sizeof(page),&page,sizeof(page));
    }
    hlight::VisibilitySetDisk visibility = m.visibility;
    if (!Append(file,&visibility,sizeof(visibility),header.visibilitySetsOffset) ||
        !Append(file,m.visibilityFaces.Base(),uint64(m.visibilityFaces.Count())*sizeof(hlight::FaceVisibilityDisk),visibility.facesOffset) ||
        !Append(file,m.visibilityEntries.Base(),uint64(m.visibilityEntries.Count())*sizeof(hlight::VisibilityEntryDisk),visibility.entriesOffset) ||
        !Append(file,m.visibilityProps.Base(),uint64(m.visibilityProps.Count())*sizeof(hlight::PropVisibilityDisk),visibility.propsOffset) ||
        !Append(file,m.visibilityMeshes.Base(),uint64(m.visibilityMeshes.Count())*sizeof(hlight::PropMeshVisibilityDisk),visibility.meshesOffset) ||
        !Append(file,m.faceSupport.Base(),m.faceSupport.Count(),visibility.faceSupportOffset) ||
        !Append(file,m.unbakedFaces.Base(),uint64(m.unbakedFaces.Count())*sizeof(hlight::UnbakedFaceDisk),visibility.unbakedFacesOffset) ||
        !Append(file,m.unbakedLightIndices.Base(),uint64(m.unbakedLightIndices.Count())*sizeof(uint32),visibility.unbakedLightIndicesOffset) ||
        !Append(file,m.visibilityPayload.Base(),m.visibilityPayload.Count(),visibility.payloadOffset)) return false;
    memcpy(file.Base()+header.visibilitySetsOffset,&visibility,sizeof(visibility));
    memcpy(file.Base()+header.modesOffset,&record,sizeof(record));
    header.fileBytes = file.Count(); memcpy(file.Base(),&header,sizeof(header));
    reinterpret_cast<hlight::FileHeader *>(file.Base())->crc32 = hlight::FileCRC32(file.Base(),file.Count());
    hlight::FileView verified; char error[256];
    if (!hlight::ValidateFile(file.Base(),file.Count(),verified,error,sizeof(error))) return Fail(error);

    CUtlVector<uint32> removed; MatchRemovedWorldlights(m.lights,removed);
    hlight::ManifestDisk manifest; memset(&manifest,0,sizeof(manifest));
    manifest.runtimeModeMask = 1u << SHADOWMAP_MODE_HDR; manifest.assetVersion = hlight::kVersion;
    V_strncpy(manifest.assetPath,s_AssetPath,sizeof(manifest.assetPath));
    manifest.mode[SHADOWMAP_MODE_LDR].sunLightIndex = -1;
    hlight::ManifestModeDisk &mm = manifest.mode[SHADOWMAP_MODE_HDR];
    const uint64 lightBytes = uint64(m.lights.Count())*sizeof(ShadowMapLightDisk), removedBytes = uint64(removed.Count())*sizeof(uint32);
    CUtlVector<byte> bytes; bytes.SetCount(int(sizeof(manifest)+lightBytes+removedBytes)); memset(bytes.Base(),0,bytes.Count());
    mm.faceLump = record.faceLump; mm.lightingLump = record.lightingLump; mm.worldlightsLump = LUMP_WORLDLIGHTS_HDR;
    mm.lightingBytes = uint32(record.lightingBytes); mm.lightingCRC32 = record.lightingCRC32; mm.facesCRC32 = record.facesCRC32;
    mm.worldlightsCRC32 = s_InputWorldlightsCRC32;
    mm.lightsOffset = sizeof(manifest); mm.lightCount = m.lights.Count();
    mm.sunLightIndex = mm.lightCount && m.lights[0].light.type == emit_skylight ? 0 : -1;
    mm.removedWorldlightsOffset = uint32(sizeof(manifest)+lightBytes); mm.removedWorldlightCount = removed.Count();
    if (lightBytes) memcpy(bytes.Base()+mm.lightsOffset,m.lights.Base(),size_t(lightBytes));
    if (removedBytes) memcpy(bytes.Base()+mm.removedWorldlightsOffset,removed.Base(),size_t(removedBytes));
    manifest.byteSize = bytes.Count(); memcpy(bytes.Base(),&manifest,sizeof(manifest));
    hlight::ManifestView mv;
    if (!hlight::ValidateManifest(bytes.Base(),bytes.Count(),LVLFLAGS_RUNTIME_SHADOWMAP_DIRECT_HDR,mv,error,sizeof(error)) ||
        !hlight::ValidateManifestAsset(verified,mv,error,sizeof(error))) return Fail(error);
    CUtlVector<byte> probeFile; char probePath[256]; ProbePath(probePath);
    if (!BuildProbeAsset(verified,probeFile)) return false;
    CUtlVector<byte> hspotFile; hspotFile.CopyArray(m.hspotBytes.Base(),m.hspotBytes.Count());
    char lightPath[MAX_PATH*2], basename[MAX_PATH]; V_FileBase(options.mapPath.String(),basename,sizeof(basename));
    if (options.lightDir.Length()) V_ComposeFileName(options.lightDir.String(),basename,lightPath,sizeof(lightPath));
    else V_strncpy(lightPath,options.mapPath.String(),sizeof(lightPath));
    V_SetExtension(lightPath,".light",sizeof(lightPath));
    return WriteLightFile(options,lightPath,bytes,file,probePath,probeFile,hspotFile);
}
