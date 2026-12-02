// Byte limits for reflected pixel scene constants, shared by the packer and renderer.
#pragma once

constexpr unsigned kMaxSceneConstantBytesDX12 = 512;
constexpr unsigned kSceneConstantDescriptorBytesDX12 = 256;

constexpr unsigned SceneConstantLimitDX12( unsigned shaderRegister )
{
	// Space 6: b0/b1 are root CBVs; b2/b3 are fixed-size CBV descriptors.
	return shaderRegister < 2 ? kMaxSceneConstantBytesDX12 : kSceneConstantDescriptorBytesDX12;
}
