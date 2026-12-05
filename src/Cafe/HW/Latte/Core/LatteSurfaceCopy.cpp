#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/LatteSurfaceCopy.h"

#include "Cafe/HW/Latte/Renderer/Renderer.h"

/* Surface copies are tricky to handle because we simulate unified memory on top of two separate memory systems: RAM and VRAM
 * Cemu may only have texture data in either RAM or VRAM, or both. And doing transfers to or from CPU can quickly become prohibitively expensive
 * So we need to make best guesses on where the data needs to come from and where it needs to go
 * A complicating factor is that texture copies are more like memcpy, in the sense that they don't care about the actual underlying pixel format
 * For example a R32F texture can be copied as RGBA8. Similiarly, different tile modes can sometimes be identical under specific circumstances
 */

void gx2SurfaceCopySoftware(
	uint8* inputData, sint32 surfSrcHeight, sint32 srcPitch, sint32 srcDepth, uint32 srcSlice, uint32 srcSwizzle, uint32 srcHwTileMode,
	uint8* outputData, sint32 surfDstHeight, sint32 dstPitch, sint32 dstDepth, uint32 dstSlice, uint32 dstSwizzle, uint32 dstHwTileMode,
	uint32 copyWidth, uint32 copyHeight, uint32 copyBpp);

void LatteSurfaceCopy_CopyInRAM(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	Latte::E_HWFMT dstHwFormat = Latte::GetHWFormat(dst.surfaceFormat);

	sint32 copyWidth = rect.width;
	sint32 copyHeight = rect.height;
	if (Latte::IsCompressedFormat(dstHwFormat))
	{
		copyWidth = (copyWidth + 3) / 4;
		copyHeight = (copyHeight + 3) / 4;
	}
	uint32 dstBpp = Latte::GetFormatBits(dstHwFormat);

	gx2SurfaceCopySoftware((uint8*)MEMPTR<void>(src.physDataAddr).GetPtr(), src.heightInTexels, src.pitch, 1, src.sliceIndex, src.swizzle, (uint32)src.tilemode,
		(uint8*)MEMPTR<void>(dst.physDataAddr).GetPtr(), dst.heightInTexels, dst.pitch, 1, dst.sliceIndex, dst.swizzle, (uint32)dst.tilemode,
		copyWidth, copyHeight, dstBpp);
}

// whether a texture holds GPU-written data that RAM doesn't have and that is still in use. A render target that was
// abandoned keeps its data, but its memory is free for the CPU to reuse (as staging memory, for instance) and RAM is what
// counts there
static bool LatteSurfaceCopy_HasLiveGPUData(LatteTexture* texture)
{
	constexpr uint32 maxAge = 2; // frames
	const uint32 frame = LatteGPUState.frameCounter;
	return texture->gpuDataNotInRAM &&
		((frame - texture->lastAccessFrameCount) <= maxAge || (texture->lastGPUWriteFrame && (frame + 1 - texture->lastGPUWriteFrame) <= maxAge));
}

// whether a texture's data in RAM is current: neither the texture nor any texture in use that shares its memory holds GPU
// data that RAM doesn't have (a texture created for a new view of rendered memory gets its data from the other one), or
// the CPU has rewritten the texture since. *reload is set when the texture must be reloaded from RAM first
static bool LatteSurfaceCopy_IsDataInRAMCurrent(LatteTexture* texture, bool* reload)
{
	// staging memory is often refilled several times per frame, but changes are only detected once per frame
	// force a check so the copy doesn't use the previous contents
	*reload = LatteTC_HasTextureChanged(texture, true);
	if (texture->gpuDataNotInRAM && !*reload)
		return false;
	for (auto& relation : texture->list_compatibleRelations)
	{
		LatteTexture* other = relation->baseTexture == texture ? relation->subTexture : relation->baseTexture;
		if (LatteSurfaceCopy_HasLiveGPUData(other))
			return false;
	}
	for (sint32 mipIndex = 0; mipIndex < texture->mipLevels; mipIndex++)
	{
		sint32 sliceCount = texture->Is3DTexture() ? std::max(1, texture->depth >> mipIndex) : texture->depth;
		for (sint32 sliceIndex = 0; sliceIndex < sliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			for (auto& overlap : sliceMipInfo->list_dataOverlap)
			{
				if (LatteSurfaceCopy_HasLiveGPUData(overlap.destTexture))
					return false;
			}
		}
	}
	return true;
}

// after a copy was also done in RAM: textures that share the destination's memory and hold GPU-written data must not take
// that RAM write for a CPU update and reload from RAM (losing what was rendered into them). They get the copied data from
// the destination texture like for any GPU copy. Textures that only mirror RAM do reload, and get the new data
static void LatteSurfaceCopy_IgnoreRAMWriteForGPUTextures(LatteTexture* destination, sint32 sliceIndex, sint32 mipIndex)
{
	auto ignore = [&](LatteTexture* other) {
		if (other != destination && LatteSurfaceCopy_HasLiveGPUData(other))
			LatteTC_ResetTextureChangeTracker(other, true);
	};
	for (auto& relation : destination->list_compatibleRelations)
		ignore(relation->baseTexture == destination ? relation->subTexture : relation->baseTexture);
	LatteTextureSliceMipInfo* sliceMipInfo = destination->sliceMipInfo + destination->GetSliceMipArrayIndex(sliceIndex, mipIndex);
	for (auto& overlap : sliceMipInfo->list_dataOverlap)
		ignore(overlap.destTexture);
}

void LatteTextureLoader_UpdateTextureSliceData(LatteTexture* tex, uint32 sliceIndex, uint32 mipIndex, MPTR physImagePtr, MPTR physMipPtr, Latte::E_DIM dim, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, uint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, bool dumpTex);

// after a copy done in RAM only: a cached texture at the destination that took data from the GPU (an earlier copy done on
// the GPU, say) gets the new data from RAM. Otherwise it keeps the old data and, being the latest GPU update of that memory,
// passes it on to any texture created there later (one with more mips, for instance), over the right data it loaded from
// RAM. Unreal Engine 3 titles (Devil's Third) stream a texture's mips into memory that held another texture this way
static void LatteSurfaceCopy_UpdateDestinationFromRAM(const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	LatteTextureView* view = LatteTextureViewLookupCache::lookupSliceMinSize(dst.physDataAddr, rect.x + rect.width, rect.y + rect.height, dst.pitch, 0, dst.sliceIndex, dst.surfaceFormat);
	if (!view || !view->baseTexture->isUpdatedOnGPU)
		return; // a texture that only mirrors RAM notices the change by itself
	LatteTexture* texture = view->baseTexture;
	LatteTextureLoader_UpdateTextureSliceData(texture, view->firstSlice, view->firstMip, texture->physAddress, texture->physMipAddress, texture->dim,
		texture->width, texture->height, texture->depth, texture->mipLevels, texture->pitch, texture->tileMode, texture->swizzle, false);
	const bool gpuDataNotInRAM = texture->gpuDataNotInRAM;
	LatteTexture_MarkDynamicTextureAsChanged(texture->baseView, view->firstSlice, view->firstMip, LatteTexture_getNextUpdateEventCounter());
	LatteTexture_RecordCopyRAMHash(texture, view->firstSlice, view->firstMip);
	texture->gpuDataNotInRAM = gpuDataNotInRAM && !(texture->mipLevels == 1 && texture->depth == 1 && rect.width >= texture->width && rect.height >= texture->height);
	texture->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
}

void LatteSurfaceCopy_copySurfaceNew(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	cemu_assert_debug(rect.x == 0 && rect.y == 0); // origin offset not yet supported

	cemu_assert_debug((rect.x + rect.width) <= dst.pitch * (Latte::IsCompressedFormat(dst.surfaceFormat)?4:1));
	cemu_assert_debug((rect.x + rect.width) <= src.pitch * (Latte::IsCompressedFormat(src.surfaceFormat)?4:1));

	// Lego games use GX2CopySurface for memcpy-style transfers in the graphics queue. Transferring not only texture data, but also vertex and index data this way
	// here we try to detect raw transfers as a special case and force a RAM copy. Check every parameter to avoid catching regular texture transfers, although a small risk still exists since we can't really distinguish these from actual textures
	// this is not a great solution, but unless we have a more generic approach it will suffice (maybe use invalidation flags as a clue?)
	const bool isRawMemoryCopy =
		rect.x == 0 && rect.y == 0 && rect.width == 64 &&
		rect.height >= 32 && rect.height <= 1024 && (rect.height & (rect.height - 1)) == 0 && // height controls the transfer size
		src.surfaceFormat == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && dst.surfaceFormat == src.surfaceFormat &&
		src.pitch == 64 && dst.pitch == 64 && src.heightInTexels == rect.height && dst.heightInTexels == rect.height &&
		src.tilemode == Latte::E_GX2TILEMODE::TM_2D_TILED_THIN1 && dst.tilemode == src.tilemode &&
		src.dim == Latte::E_DIM::DIM_2D && dst.dim == Latte::E_DIM::DIM_2D &&
		src.sliceIndex == 0 && dst.sliceIndex == 0 && src.aa == 0 && dst.aa == 0 &&
		src.swizzle == 0x000D0000 && dst.swizzle == src.swizzle &&
		(src.physDataAddr & 0x7FF) == 0 && (dst.physDataAddr & 0x7FF) == 0;
	if (isRawMemoryCopy)
	{
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		return;
	}

	if (src.tilemode == Latte::E_GX2TILEMODE::TM_LINEAR_SPECIAL)
	{
		// todo - it's technically possible for a matching linear texture to be in the texture cache already
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		LatteSurfaceCopy_UpdateDestinationFromRAM(dst, rect);
		return;
	}

	// look up source texture
	// todo - for non-zero slices heightInTexels matters (used to calculate the slice size). We should take this into account during lookup
	LatteTexture* sourceTexture = nullptr;
	LatteTextureView* sourceView = LatteTC_GetTextureSliceViewOrTryCreate(src.physDataAddr, MPTR_NULL, src.surfaceFormat, Latte::MakeHWTileMode(src.tilemode), rect.x + rect.width, rect.y + rect.height, 1, src.pitch, src.swizzle, src.sliceIndex, 0);
	if (sourceView == nullptr)
	{
		// source texture doesn't exist (yet) in texture cache
		// operate on RAM instead
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		LatteSurfaceCopy_UpdateDestinationFromRAM(dst, rect);
		return;
	}
	LatteTexture_UpdateDataToLatest(sourceView->baseTexture);
	sourceTexture = sourceView->baseTexture;
	if (sourceTexture->reloadFromDynamicTextures)
	{
		LatteTexture_UpdateCacheFromDynamicTextures(sourceTexture);
		sourceTexture->reloadFromDynamicTextures = false;
	}
	// special case: RAM copy from cached texture to linear special format
	if (dst.tilemode == Latte::E_GX2TILEMODE::TM_LINEAR_SPECIAL)
	{
		cemu_assert_debug(rect.x == 0 && rect.y == 0);
		LatteTextureReadback_ReadbackToLinearBlocking(sourceView, MEMPTR<uint8>(dst.physDataAddr).GetPtr(), rect.width, rect.height, dst.pitch);
		return;
	}
	// If the source's data in RAM is current (it holds no GPU data that RAM doesn't have), the copy is also done in RAM, as
	// on the hardware. Otherwise the destination's RAM keeps its previous contents and any later reload of the destination from
	// RAM (a texture that covers it with more mips or a different view, or one recreated after cache eviction) shows that
	// old data, often a texture that used the memory before. Games that load textures via staging surfaces and
	// GX2CopySurface (Unreal Engine 3 titles, e.g. Devil's Third) run into this
	bool reloadSource = false;
	const bool sourceDataInRAM = !src.aa && !dst.aa && !sourceTexture->isDepth && LatteSurfaceCopy_IsDataInRAMCurrent(sourceTexture, &reloadSource);
	if (reloadSource) // the check above took the change, so reload whichever way the copy goes
		LatteTexture_ReloadData(sourceTexture);
	if (sourceDataInRAM)
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
	// look up destination texture
	LatteTexture* destinationTexture = nullptr;
	LatteTextureView* destinationView = LatteTextureViewLookupCache::lookupSliceMinSize(dst.physDataAddr, rect.x + rect.width, rect.y + rect.height, dst.pitch, 0, dst.sliceIndex, dst.surfaceFormat);
	// todo - Instead of lookupSliceMinSize lookup the base texture by data range instead and return mip/slice index
	if (destinationView)
		destinationTexture = destinationView->baseTexture;
	// create destination texture if it doesnt exist
	const bool destinationCreated = destinationTexture == nullptr;
	if (!destinationTexture)
	{
		uint32 dstSurfaceWidth = dst.pitch;
		uint32 dstSurfaceHeight = dst.heightInTexels;
		if (Latte::IsCompressedFormat(dst.surfaceFormat))
		{
			dstSurfaceWidth *= 4;
			dstSurfaceHeight *= 4;
		}
		auto dimBase = dst.dim;
		if (dst.dim == Latte::E_DIM::DIM_CUBEMAP)
			dimBase = dst.sliceIndex > 0 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D; // cubemaps need to have a depth that is a multiple of 6, so instead we create the target as 2D/2D_ARRAY
		destinationView = LatteTexture_CreateMapping(dst.physDataAddr, MPTR_NULL, dstSurfaceWidth, dstSurfaceHeight, dst.sliceIndex + 1, dst.pitch, Latte::MakeHWTileMode(dst.tilemode), dst.swizzle, 0, 1, dst.sliceIndex, 1, dst.surfaceFormat, dimBase, Latte::IsMSAA(dst.dim) ? Latte::E_DIM::DIM_2D_MSAA : Latte::E_DIM::DIM_2D, false);
		destinationTexture = destinationView->baseTexture;
	}
	// copy texture
	if (sourceTexture && destinationTexture)
	{
		// mark source and destination texture as still in use
		LatteTC_MarkTextureStillInUse(destinationTexture);
		LatteTC_MarkTextureStillInUse(sourceTexture);
		sint32 realSrcSlice = src.sliceIndex;
		if (LatteTexture_doesEffectiveRescaleRatioMatch(sourceTexture, sourceView->firstMip, destinationTexture, destinationView->firstMip))
		{
			cemu_assert_debug(rect.x == 0 && rect.y == 0);
			sint32 copyWidth = rect.width;
			sint32 copyHeight = rect.height;
			sint32 effectiveCopyWidth = copyWidth;
			sint32 effectiveCopyHeight = copyHeight;
			LatteTexture_scaleToEffectiveSize(sourceTexture, &effectiveCopyWidth, &effectiveCopyHeight, 0);
			// copy slice
			if (sourceView->baseTexture->isDepth != destinationView->baseTexture->isDepth)
				g_renderer->surfaceCopy_copySurfaceWithFormatConversion(sourceTexture, sourceView->firstMip, sourceView->firstSlice, destinationTexture, destinationView->firstMip, destinationView->firstSlice, copyWidth, copyHeight);
			else
				g_renderer->texture_copyImageSubData(sourceTexture, sourceView->firstMip, 0, 0, realSrcSlice, destinationTexture, destinationView->firstMip, 0, 0, destinationView->firstSlice, effectiveCopyWidth, effectiveCopyHeight, 1);
			const uint64 eventCounter = LatteTexture_getNextUpdateEventCounter();
			LatteTexture_MarkDynamicTextureAsChanged(destinationTexture->baseView, destinationView->firstSlice, destinationView->firstMip, eventCounter);
			LatteTexture_RecordCopyRAMHash(destinationTexture, destinationView->firstSlice, destinationView->firstMip);
			// copied in RAM as well: RAM holds what the destination holds if the copy filled it, or if it was just created
			// from RAM for the copy (so a texture filled this way can be copied on in RAM too, as games do when they move
			// textures around in memory)
			if (sourceDataInRAM && destinationTexture->mipLevels == 1 && destinationTexture->depth == 1 &&
				(destinationCreated || (copyWidth >= destinationTexture->width && copyHeight >= destinationTexture->height)))
				destinationTexture->gpuDataNotInRAM = false;
		}
		else
		{
			debug_printf("gx2CP_itHLECopySurface(): Copy texture with non-matching effective size\n");
		}
		// (forced after a RAM copy: the destination's RAM now matches the texture, which must not be reloaded for it)
		LatteTC_ResetTextureChangeTracker(destinationTexture, sourceDataInRAM);
		if (sourceDataInRAM)
			LatteSurfaceCopy_IgnoreRAMWriteForGPUTextures(destinationTexture, destinationView->firstSlice, destinationView->firstMip);
		// flag texture as updated
		destinationTexture->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
		LatteTC_FlagSliceAsGPUUpdated(destinationTexture, destinationView->firstSlice, destinationView->firstMip);
	}
	else
		debug_printf("Source or destination texture does not exist\n");
	// if the texture is updated from a tiled to a linear format it's a strong indicator for CPU reads
	// in which case we should sync the texture back to CPU RAM
	// we have to be conservative here because readback is expensive
	const bool sourceIsLinear = sourceTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || sourceTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL;
	const bool destinationIsLinear = destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL;
	bool shouldReadback = !sourceIsLinear && destinationIsLinear;
	// special case for Bayonetta 2 (note: Art Academy also triggers this, but likely doesn't actually need readback)
	if (destinationTexture->width == 8 && destinationTexture->height == 8 && destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1)
	{
		shouldReadback = true;
	}
	if (shouldReadback)
	{
		LatteTextureReadback_Initate(destinationView);
	}
}
