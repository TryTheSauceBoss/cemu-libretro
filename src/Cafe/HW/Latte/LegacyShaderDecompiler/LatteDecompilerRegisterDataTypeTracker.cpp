#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/LatteShaderAssembly.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInstructions.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInternal.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"

void LatteDecompiler_analyzeDataTypes(LatteDecompilerShaderContext* shaderContext)
{
	// determine default type
	if (shaderContext->analyzer.usesIntegerValues)
	{
		shaderContext->typeTracker.defaultDataType = LATTE_DECOMPILER_DTYPE_SIGNED_INT;
		shaderContext->typeTracker.genIntReg = true;
	}
	else
	{
		shaderContext->typeTracker.defaultDataType = LATTE_DECOMPILER_DTYPE_FLOAT;
		shaderContext->typeTracker.genFloatReg = true;
	}
	// determine register representation
	// Indexed GPR writes (R[n+AR] = x) turn all 128 GPRs into one dynamically indexed array. The Qualcomm driver's shader
	// compiler crashes on that (Tekken Tag Tournament 2: a 4x4 gather that fills R22..R37; Pikmin 3: an insertion sort
	// over R8..R15, SIGSEGV in vkCreateGraphicsPipelines). There the GPRs stay separate variables: an indexed write
	// becomes a switch over the registers in use at the end of the instruction group, and an indexed read the select
	// chain. From Fractal (dfdx047/Fractal 1293cd7d, ab851c1a)
	if (shaderContext->analyzer.usesRelativeGPRWrite)
	{
		const bool isMetal = g_renderer && g_renderer->GetType() == RendererAPI::Metal; // the MSL emitter only has the array form
		if (g_renderer && g_renderer->UseRelativeWriteSwitch() && !isMetal && !shaderContext->analyzer.relativeGPRWriteNeedsArray)
		{
			shaderContext->typeTracker.switchRelativeGPRWrites = true;
			// Registers only reached through the index would be missing from the read chain and the write switch: mark
			// everything from the lowest indexed base up to 8 above the highest register the shader names (the clause
			// temporaries R124..R127 are never indexed)
			if (shaderContext->analyzer.usesRelativeGPRRead)
			{
				sint32 highest = -1;
				for (sint32 i = 0; i < 124; i++)
				{
					if ((shaderContext->analyzer.gprUseMask[i / 8] & (1 << (i % 8))) != 0)
						highest = i;
				}
				const sint32 last = std::min(highest + 8, 123);
				for (sint32 i = std::max(shaderContext->analyzer.lowestRelativeGPR, 0); i <= last; i++)
					shaderContext->analyzer.gprUseMask[i / 8] |= (1 << (i % 8));
			}
		}
		else
			shaderContext->typeTracker.useArrayGPRs = true;
	}
}