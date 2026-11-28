/*=============================================================================
    FruCoRe_Texture.cpp: Unreal support code for Apple Metal.
    Copyright 2023 OldUnreal. All Rights Reserved.

    Revision history:
    * Created by Stijn Volckaert
=============================================================================*/

#include "FruCoRe.h"

/*-----------------------------------------------------------------------------
    P8ToRGBA8 - P8 is not a format GPUs support natively, so we convert all P8
    textures to RGBA8 before uploading them to the GPU.
 
    This function needs to handle Unreal Engine's masked rendering feature.
    When rendering a polygon that has the PF_Masked polyflag set, all texels
    with palette index 0 should be fully transparent. We handle this by 
    changing the palette color at index 0 to #00000000.
 
    Keep in mind that this means we might have to keep two copies of each P8
    texture around: one with a masked out palette[0] color (suitable for
    PF_Masked rendering) and one with the original palette[0] color (for all
    other polyflags).
-----------------------------------------------------------------------------*/
static BYTE* P8ScratchBuffer = nullptr;
static INT P8ScratchBufferSize = 0;

BYTE* P8ToRGBA8(FTextureInfo& Info, DWORD PolyFlags, INT MipLevel)
{
    FColor  LocalPal[256];
    FColor* Palette = Info.Palette;

    if (PolyFlags & PF_Masked)
    {
        appMemcpy(LocalPal, Info.Palette, 256 * sizeof(FColor));
        LocalPal[0] = FColor(0, 0, 0, 0);
        Palette = LocalPal;
    }
    
    auto Mip = Info.Mips[MipLevel];
    INT Count = Mip->USize * Mip->VSize;
    INT RequiredSize = Count * sizeof(DWORD);

    if (RequiredSize > P8ScratchBufferSize)
    {
        delete[] P8ScratchBuffer;
        P8ScratchBuffer = new BYTE[RequiredSize];
        P8ScratchBufferSize = RequiredSize;
    }

    DWORD* Ptr = reinterpret_cast<DWORD*>(P8ScratchBuffer);

    Info.Load();
    const BYTE* Src = Mip->DataPtr;

    INT i = 0;
    const INT Count4 = Count & ~3;
    for (; i < Count4; i += 4)
    {
        Ptr[i]   = GET_COLOR_DWORD(Palette[Src[i]]);
        Ptr[i+1] = GET_COLOR_DWORD(Palette[Src[i+1]]);
        Ptr[i+2] = GET_COLOR_DWORD(Palette[Src[i+2]]);
        Ptr[i+3] = GET_COLOR_DWORD(Palette[Src[i+3]]);
    }
    for (; i < Count; i++)
        Ptr[i] = GET_COLOR_DWORD(Palette[Src[i]]);
    
    return P8ScratchBuffer;
}

/*-----------------------------------------------------------------------------
    RegisterTextureFormats - Note: I have not reviewed any of the block sizes!
-----------------------------------------------------------------------------*/
void UFruCoReRenderDevice::RegisterTextureFormats()
{
    TextureFormats.Set(TEXF_P8      , {MTL::PixelFormatRGBA8Unorm   , 4, &P8ToRGBA8 });
    TextureFormats.Set(TEXF_RGBA8_  , {MTL::PixelFormatRGBA8Unorm   , 4, nullptr    });
    TextureFormats.Set(TEXF_BGRA8   , {MTL::PixelFormatRGBA8Unorm   , 4, nullptr    });
    TextureFormats.Set(TEXF_BGRA8_LM, {MTL::PixelFormatRGBA8Unorm   , 4, nullptr    });
    TextureFormats.Set(TEXF_BC1     , {MTL::PixelFormatBC1_RGBA     , 2, nullptr    });
    TextureFormats.Set(TEXF_BC2     , {MTL::PixelFormatBC2_RGBA     , 4, nullptr    });
    TextureFormats.Set(TEXF_BC3     , {MTL::PixelFormatBC3_RGBA     , 4, nullptr    });
    TextureFormats.Set(TEXF_BC4     , {MTL::PixelFormatBC4_RUnorm   , 4, nullptr    });
    TextureFormats.Set(TEXF_BC5     , {MTL::PixelFormatBC5_RGUnorm  , 4, nullptr    });
    TextureFormats.Set(TEXF_BC6H    , {MTL::PixelFormatBC6H_RGBFloat, 4, nullptr    });
    TextureFormats.Set(TEXF_BC7     , {MTL::PixelFormatBC7_RGBAUnorm, 4, nullptr    });
}

/*-----------------------------------------------------------------------------
    FixCacheID - Masked P8 textures have the alpha byte of their Palette[0]
    color set to 0, but non-masked textures have non-zero alpha bytes for this
    palette color. This means we potentially need two copies of each P8
    texture: one with a masked Palette[0].A and one with the original
    Palette[0].A. FixCacheID ensures that these two copies have different
    cache IDs.
-----------------------------------------------------------------------------*/
static void FixCacheID(FTextureInfo& Info, DWORD PolyFlags)
{
    if ((PolyFlags & PF_Masked) && Info.Format == TEXF_P8)
    {
        // We're writing this tag into unused CacheID bits
        Info.CacheID |= MASKED_TEXTURE_TAG;
    }
}

/*-----------------------------------------------------------------------------
    UseLinearStorage - a buffer-backed texture keeps its pixels in rows, so an
    update is a memcpy. Metal only allows it for single-mip, uncompressed textures
-----------------------------------------------------------------------------*/
bool UFruCoReRenderDevice::UseLinearStorage(const FTextureInfo& Info)
{
    if (Info.NumMips != 1)
        return false;
#if UNREAL_TOURNAMENT_OLDUNREAL
    if (Info.Format == TEXF_BGRA8_LM)
        return true;
#endif
    // P8 converts to RGBA8; compressed formats can't be linear
    return Info.bRealtime && (Info.Format == TEXF_P8 || Info.Format == TEXF_RGBA8_ || Info.Format == TEXF_BGRA8);
}

static void CopyRows(BYTE* Dst, NS::UInteger DstPitch, const BYTE* Src, INT SrcPitch, INT RowBytes, INT Rows)
{
    for (INT Row = 0; Row < Rows; ++Row)
        appMemcpy(Dst + Row * DstPitch, Src + Row * SrcPitch, RowBytes);
}

/*-----------------------------------------------------------------------------
    SetTexture
-----------------------------------------------------------------------------*/
void UFruCoReRenderDevice::SetTexture(INT TexNum, FTextureInfo &Info, DWORD PolyFlags, FLOAT PanBias)
{
    FixCacheID(Info, PolyFlags);
    
    // Fast path: skip hash lookup if same texture is already bound and unchanged
    CachedTexture* Bound = BoundTextures[TexNum];
    if (Bound && Bound->CacheID == Info.CacheID
#if UNREAL_TOURNAMENT_OLDUNREAL
        && !Info.NeedsRealtimeUpdate(Bound->RealTimeChangeCount)
#else
        && !Info.bRealtimeChanged
#endif
    )
    {
        Bound->UPan  = Info.Pan.X + PanBias * Info.UScale;
        Bound->VPan  = Info.Pan.Y + PanBias * Info.VScale;
        Bound->UMult = 1.f / (Info.UScale * static_cast<FLOAT>(Info.USize));
        Bound->VMult = 1.f / (Info.VScale * static_cast<FLOAT>(Info.VSize));
        return;
    }
    
    CachedTexture* Texture = BindMap.FindRef(Info.CacheID);

#if UNREAL_TOURNAMENT_OLDUNREAL
    if (Texture && !Info.NeedsRealtimeUpdate(Texture->RealTimeChangeCount))
//#elif ENGINE_VERSION==227
//	if (Texture && (!Info.bRealtimeChanged || Info.RenderTag != Texture->RealTimeChangeCount))
#else
	if (Texture && !Info.bRealtimeChanged)
#endif
    {
        if (BoundTextures[TexNum] != Texture)
            Shaders[ActiveProgram]->Flush();
    }
    else
    {
        Shaders[ActiveProgram]->Flush();
		
#if !UNREAL_TOURNAMENT_OLDUNREAL
		Info.bRealtimeChanged = false;
#endif
        
        MTL::Texture* MetalTexture = Texture ? Texture->Texture : nullptr;
        MTL::Buffer* LinearBuffer = Texture ? Texture->LinearBuffer : nullptr;
        NS::UInteger LinearPitch = Texture ? Texture->LinearPitch : 0;

        BOOL bShouldDeleteTextureData = FALSE;
        BYTE* TextureData = nullptr;
        
        // Look up the texture format
        auto TextureFormat = TextureFormats.Find(Info.Format);
        if (!TextureFormat)
        {
            debugf(TEXT("Frucore: Unsupported texture format: %d (%ls)"), Info.Format, *FTextureFormatString(Info.Format));
            
            // Generate checkerboard texture (code copied from XOpenGLDrv)
            DWORD PaletteBM[16] =
            {
                0x00000000u, 0x000000FFu, 0x0000FF00u, 0x0000FFFFu,
                0x00FF0000u, 0x00FF00FFu, 0x00FFFF00u, 0x00FFFFFFu,
                0xFF000000u, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FFFFu,
                0xFFFF0000u, 0xFFFF00FFu, 0xFFFFFF00u, 0xFFFFFFFFu,
            };
            TextureData = new BYTE[256 * 256 * 4];
            DWORD* Ptr = reinterpret_cast<DWORD*>(TextureData);
            for (INT i = 0; i < (256 * 256); i++)
                *Ptr++ = PaletteBM[(i / 16 + i / (256 * 16)) % 16];
            bShouldDeleteTextureData = TRUE;
        }
        
        // Allocate a new texture
        if (!Texture)
        {
            MTL::TextureDescriptor* TextureDescriptor = MTL::TextureDescriptor::alloc()->init();
            TextureDescriptor->setWidth( Info.USize );
            TextureDescriptor->setHeight( Info.VSize );
            TextureDescriptor->setTextureType( MTL::TextureType2D );
            TextureDescriptor->setStorageMode( MTL::StorageModeShared );
            TextureDescriptor->setUsage( MTL::TextureUsageShaderRead );
#if UNREAL_TOURNAMENT_OLDUNREAL
            // Lightmaps are rewritten every frame, and writes to the GPU-optimized layout are slow
            if (Info.Format == TEXF_BGRA8_LM)
                TextureDescriptor->setAllowGPUOptimizedContents(false);
#endif
            TextureDescriptor->setPixelFormat(TextureFormat ? TextureFormat->MetalFormat : MTL::PixelFormatRGBA8Unorm);
            TextureDescriptor->setMipmapLevelCount( Info.NumMips );

            if (TextureFormat && UseLinearStorage(Info))
            {
                const NS::UInteger Align = Device->minimumLinearTextureAlignmentForPixelFormat(TextureFormat->MetalFormat);
                LinearPitch  = (Info.USize * TextureFormat->BlockSize + Align - 1) / Align * Align;
                LinearBuffer = Device->newBuffer(LinearPitch * Info.VSize, MTL::ResourceStorageModeShared);
                MetalTexture = LinearBuffer->newTexture(TextureDescriptor, 0, LinearPitch);
            }
            else
                MetalTexture = Device->newTexture(TextureDescriptor);
            TextureDescriptor->release();
        }
        
        Info.Load();
        
        for (INT MipLevel = 0; MipLevel < Info.NumMips; ++MipLevel)
        {
            auto VSize = Info.Mips[MipLevel]->VSize;
            auto USize = Info.Mips[MipLevel]->USize;
            
            // Move the texture data into the Metal texture backing store
            if (TextureFormat && TextureFormat->ConversionFunction)
            {
                TextureData = TextureFormat->ConversionFunction(Info, PolyFlags, MipLevel);
            }
            else if (TextureFormat)
            {
                TextureData = Info.Mips[MipLevel]->DataPtr;
            }
            
            if (LinearBuffer)
                CopyRows(static_cast<BYTE*>(LinearBuffer->contents()), LinearPitch, TextureData, USize * TextureFormat->BlockSize, USize * TextureFormat->BlockSize, VSize);
            else
                MetalTexture->replaceRegion(MTL::Region(0, 0, 0, USize, VSize, 1), MipLevel, TextureData, USize * TextureFormat->BlockSize);
        }

		if (!Texture)
		{
			Texture = new CachedTexture;
			Texture->CacheID = Info.CacheID;
			Texture->Texture = MetalTexture;
			Texture->LinearBuffer = LinearBuffer;
			Texture->LinearPitch = LinearPitch;
			BindMap.Set(Info.CacheID, Texture);
		}
		
#if UNREAL_TOURNAMENT_OLDUNREAL
		Texture->RealTimeChangeCount = Info.Texture ? Info.Texture->RealtimeChangeCount : 0;
#elif ENGINE_VERSION==227
		Texture->RealTimeChangeCount = static_cast<INT>(Info.RenderTag);
#else
		Texture->RealTimeChangeCount = 0;
#endif
		
        if (bShouldDeleteTextureData)
            delete[] TextureData;
    }
    
    if (BoundTextures[TexNum] != Texture)
    {
        CommandEncoder->setFragmentTexture(Texture->Texture, TexNum);
        BoundTextures[TexNum] = Texture;
    }
    
    // recalculate texture params
    Texture->UPan  = Info.Pan.X + PanBias * Info.UScale;
    Texture->VPan  = Info.Pan.Y + PanBias * Info.VScale;
    Texture->UMult = 1.f / (Info.UScale * static_cast<FLOAT>(Info.USize));
    Texture->VMult = 1.f / (Info.VScale * static_cast<FLOAT>(Info.VSize));
}

#if UNREAL_TOURNAMENT_OLDUNREAL
/*-----------------------------------------------------------------------------
    UpdateTextureRect
-----------------------------------------------------------------------------*/
void UFruCoReRenderDevice::UpdateTextureRect(FTextureInfo& Info, INT U, INT V, INT UL, INT VL)
{
    if (UL <= 0 || VL <= 0 || Info.NumMips <= 0 || !Info.Mips[0] || !Info.Mips[0]->DataPtr)
        return;
    
    CachedTexture* Texture = BindMap.FindRef(Info.CacheID);
    if (!Texture || !Texture->Texture)
        return;
    
    auto TextureFormat = TextureFormats.Find(Info.Format);
    if (!TextureFormat)
        return;
    
    const INT USize = Info.Mips[0]->USize;
    const INT BytesPerRow = USize * TextureFormat->BlockSize;
    BYTE* RectStart = Info.Mips[0]->DataPtr + (V * BytesPerRow) + (U * TextureFormat->BlockSize);

    if (Texture->LinearBuffer)
    {
        BYTE* Dst = static_cast<BYTE*>(Texture->LinearBuffer->contents()) + V * Texture->LinearPitch + U * TextureFormat->BlockSize;
        CopyRows(Dst, Texture->LinearPitch, RectStart, BytesPerRow, UL * TextureFormat->BlockSize, VL);
    }
    else
        Texture->Texture->replaceRegion(MTL::Region(U, V, 0, UL, VL, 1), 0, RectStart, BytesPerRow);
    Info.bRealtimeChanged = 0;
}
#endif
