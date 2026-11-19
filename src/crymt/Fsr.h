// AMD FidelityFX Super Resolution (Fsr.cpp) through the FidelityFX API: native anti-aliasing, one of the D3D12 back
// end's anti-aliasing modes (GiControl.h kAaFsr). The signed loader and upscaler DLLs of FidelityFX SDK 2.4 sit in
// CryMT\fidelityfx; the API takes the newest upscaler the GPU runs (FSR 4 on AMD cards it supports, FSR 3.1.5 else).
#pragma once
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>

#include "DlssScene.h"

namespace fsr
{
void Init(void (*log)(const char*)); // the log for its messages (no loading yet)
// The DLLs load (tried once, on the first call): the mode can be chosen.
bool Available();
// The context fits this size (none yet counts as fitting); else the caller waits for the GPU and calls DestroyContext.
bool ContextFits(uint32_t width, uint32_t height, bool ownExposure);
void DestroyContext();
void ForgetHistory(); // another anti-aliasing mode ran: the next frame starts a new history

struct Images
{
    ID3D12Resource* color;    // the scene's HDR colour (render size = output size), shader-resource state
    ID3D12Resource* depth;    // R32_FLOAT device depth (0 near .. 1 far), shader-resource state
    ID3D12Resource* mvec;     // motion vectors in UV units, current -> previous, shader-resource state
    ID3D12Resource* exposure; // 1x1 R32F (CryMT's exposure pass) or null: FSR's auto exposure
    ID3D12Resource* reactive; // R16F bias towards the current colour (water, particles) or null
    ID3D12Resource* output;   // colour's format, unordered-access state
    uint32_t width, height;
};

// FSR native AA on the list; the caller restores its own list state afterwards (descriptor heaps, root signature).
bool Dispatch(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Images& images, const DlssSceneInfo& scene);
const char* ProviderName(); // the upscaler the API chose ("" before the first context)
void WriteStats(FILE* f);
} // namespace fsr
