//========= Copyright Valve Corporation, All rights reserved. ============//
#include "restir_vulkan_internal.h"
#include "mathlib/anorms.h"
#include <limits.h>

static VkAccelerationStructureGeometryKHR TriangleGeometry( VkDeviceAddress vertices, unsigned int triangles, bool opaque )
{
	VkAccelerationStructureGeometryKHR geometry = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
	geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	geometry.flags = opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
	geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	geometry.geometry.triangles.vertexData.deviceAddress = vertices;
	geometry.geometry.triangles.vertexStride = sizeof( float ) * 3;
	geometry.geometry.triangles.maxVertex = triangles ? triangles * 3 - 1 : 0;
	geometry.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
	return geometry;
}
static void SubmitSceneDispatch( CReSTIRVulkanDevice::Impl &gpu, ReSTIRPipeline pipeline,
	unsigned int count, unsigned int pass )
{
	unsigned int first = 0;
	const unsigned int itemLimit = gpu.DispatchItemLimit();
	double slowestItemSeconds = 0.0;
	unsigned int chunkItems = MIN( MIN( RESTIR_SUBMIT_INITIAL_ITEMS, RESTIR_SUBMIT_MAX_ITEMS ), itemLimit );
	while ( first < count )
	{
		const unsigned int chunk = MIN( chunkItems, count - first );
		VkCommandBuffer command = gpu.BeginCommands();
		gpu.DispatchRange( command, pipeline, first, chunk, pass );
		gpu.Barrier( command );
		const double submitStart = Plat_FloatTime();
		gpu.Submit( command );
		gpu.Wait();
		const double submitSeconds = Plat_FloatTime() - submitStart;
		if ( submitSeconds > 0.0 )
		{
			slowestItemSeconds = MAX( slowestItemSeconds, submitSeconds / (double)chunk );
			const double desired = 0.5 / slowestItemSeconds;
			const double growth = submitSeconds < RESTIR_SUBMIT_TARGET_SECONDS * 0.25 ?
				(double)chunkItems * 2.0 : (double)chunkItems;
			const unsigned int next = submitSeconds >= RESTIR_SUBMIT_TARGET_SECONDS ?
				(unsigned int)MAX( (double)RESTIR_SUBMIT_MIN_ITEMS, (double)chunkItems * 0.25 ) :
				(unsigned int)MIN( (double)RESTIR_SUBMIT_MAX_ITEMS,
					MIN( (double)itemLimit, MIN( growth, desired ) ) );
			chunkItems = MAX( RESTIR_SUBMIT_MIN_ITEMS, next );
		}
		first += chunk;
		gpu.ReportProgress( "scene-bvh", first, count );
	}
}


static VkAccelerationStructureBuildGeometryInfoKHR BuildInfo( VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR *geometry )
{
	VkAccelerationStructureBuildGeometryInfoKHR build = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
	build.type = type;
	build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	build.geometryCount = 1;
	build.pGeometries = geometry;
	return build;
}

void CReSTIRVulkanDevice::Impl::PlanAcceleration()
{
	VkDeviceSize scratchBytes = 0;
	const unsigned int classMasks[2] = { RESTIR_TRI_SHADOW, RESTIR_TRI_WORLDFACE };
	for ( int maskIndex = 0; maskIndex < 2; ++maskIndex )
	{
		for ( int nonopaque = 0; nonopaque < 2; ++nonopaque )
		{
			ReSTIRAcceleration acceleration;
			acceleration.mask = classMasks[maskIndex];
			acceleration.firstPrimitive = hardwarePrimitiveMap.Count();
			FOR_EACH_VEC( scene->triangles, i )
			{
				const ReSTIRGpuTriangle &triangle = scene->triangles[i];
				if ( !( triangle.flags & acceleration.mask ) || ( ( triangle.flags & RESTIR_TRI_NONOPAQUE ) != 0 ) != ( nonopaque != 0 ) )
					continue;
				hardwarePrimitiveMap.AddToTail( i );
				const float *vertices[3] = { triangle.v0, triangle.v1, triangle.v2 };
				for ( int v = 0; v < 3; ++v )
					for ( int axis = 0; axis < 3; ++axis )
						hardwareVertices.AddToTail( vertices[v][axis] );
				++acceleration.primitiveCount;
			}
			if ( !acceleration.primitiveCount )
				continue;
			if ( acceleration.firstPrimitive > 0xFFFFFFu )
				Fail( "hardware primitive map exceeds the 24-bit instanceCustomIndex range" );
			VkAccelerationStructureGeometryKHR geometry = TriangleGeometry( 0, acceleration.primitiveCount, !nonopaque );
			VkAccelerationStructureBuildGeometryInfoKHR build = BuildInfo( VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geometry );
			getAccelerationSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build, &acceleration.primitiveCount, &acceleration.sizes );
			scratchBytes = MAX( scratchBytes, acceleration.sizes.buildScratchSize );
			blas.AddToTail( acceleration );
		}
	}
	// Binding 21 was planned before the class expansion; resize its unbound buffer now.
	vkDestroyBuffer( device, buffers[RESTIR_BIND_HW_PRIM_MAP].handle, NULL );
	buffers[RESTIR_BIND_HW_PRIM_MAP].handle = VK_NULL_HANDLE;
	int newMap = AddBuffer( (VkDeviceSize)hardwarePrimitiveMap.Count() * sizeof( unsigned int ), true );
	buffers[RESTIR_BIND_HW_PRIM_MAP] = buffers[newMap];
	buffers.Remove( newMap );
	FOR_EACH_VEC( blas, i )
	{
		blas[i].vertexBuffer = AddBuffer( (VkDeviceSize)blas[i].primitiveCount * 9 * sizeof( float ), true, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR );
		blas[i].storageBuffer = AddBuffer( blas[i].sizes.accelerationStructureSize, true, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR );
	}
	instanceBuffer = AddBuffer( (VkDeviceSize)MAX( 1, blas.Count() ) * sizeof( VkAccelerationStructureInstanceKHR ), true, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR );
	VkAccelerationStructureGeometryKHR instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
	instances.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	instances.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	VkAccelerationStructureBuildGeometryInfoKHR build = BuildInfo( VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &instances );
	unsigned int count = blas.Count();
	getAccelerationSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build, &count, &tlas.sizes );
	tlas.primitiveCount = count;
	tlas.storageBuffer = AddBuffer( tlas.sizes.accelerationStructureSize, true, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR );
	scratchBytes = MAX( scratchBytes, tlas.sizes.buildScratchSize );
	scratchBuffer = AddBuffer( scratchBytes + scratchAlignment - 1, false );
}

void CReSTIRVulkanDevice::Impl::BuildAcceleration()
{
	FOR_EACH_VEC( blas, i )
	{
		ReSTIRAcceleration &acceleration = blas[i];
		Upload( acceleration.vertexBuffer, hardwareVertices.Base() + (VkDeviceSize)acceleration.firstPrimitive * 9, (VkDeviceSize)acceleration.primitiveCount * 9 * sizeof( float ) );
		VkAccelerationStructureCreateInfoKHR create = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
		create.buffer = buffers[acceleration.storageBuffer].handle;
		create.size = acceleration.sizes.accelerationStructureSize;
		create.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		Check( createAcceleration( device, &create, NULL, &acceleration.handle ), "vkCreateAccelerationStructureKHR(BLAS)" );
	}
	VkAccelerationStructureCreateInfoKHR create = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
	create.buffer = buffers[tlas.storageBuffer].handle;
	create.size = tlas.sizes.accelerationStructureSize;
	create.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
	Check( createAcceleration( device, &create, NULL, &tlas.handle ), "vkCreateAccelerationStructureKHR(TLAS)" );
	Wait();
	const double blasStart = Plat_FloatTime();
	VkDeviceAddress scratchAddress = ( BufferAddress( scratchBuffer ) + scratchAlignment - 1 ) & ~( scratchAlignment - 1 );
	FOR_EACH_VEC( blas, i )
	{
		ReSTIRAcceleration &acceleration = blas[i];
		unsigned int triangle = hardwarePrimitiveMap[acceleration.firstPrimitive];
		bool opaque = !( scene->triangles[triangle].flags & RESTIR_TRI_NONOPAQUE );
		VkAccelerationStructureGeometryKHR geometry = TriangleGeometry( BufferAddress( acceleration.vertexBuffer ), acceleration.primitiveCount, opaque );
		VkAccelerationStructureBuildGeometryInfoKHR build = BuildInfo( VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geometry );
		build.dstAccelerationStructure = acceleration.handle;
		build.scratchData.deviceAddress = scratchAddress;
		VkAccelerationStructureBuildRangeInfoKHR range = {};
		range.primitiveCount = acceleration.primitiveCount;
		const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
		VkCommandBuffer command = BeginCommands();
		cmdBuildAcceleration( command, 1, &build, &ranges );
		VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		vkCmdPipelineBarrier( command, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, NULL, 0, NULL );
		Submit( command );
		Wait();
		ReportProgress( "scene-bvh", (unsigned int)i + 1, (unsigned int)blas.Count() );
	}
	timings.sceneBuildMs += ( Plat_FloatTime() - blasStart ) * 1000.0;
	CUtlVector<VkAccelerationStructureInstanceKHR> instances;
	instances.SetCount( blas.Count() );
	FOR_EACH_VEC( blas, i )
	{
		VkAccelerationStructureInstanceKHR &instance = instances[i];
		memset( &instance, 0, sizeof( instance ) );
		instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1;
		instance.instanceCustomIndex = blas[i].firstPrimitive;
		instance.mask = blas[i].mask;
		instance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
		VkAccelerationStructureDeviceAddressInfoKHR address = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
		address.accelerationStructure = blas[i].handle;
		instance.accelerationStructureReference = getAccelerationAddress( device, &address );
	}
	Upload( instanceBuffer, instances.Base(), (VkDeviceSize)instances.Count() * sizeof( VkAccelerationStructureInstanceKHR ) );
	Wait();
	ResetQueries();
	VkCommandBuffer command = BeginCommands();
	unsigned int start = Timestamp( command );
	unsigned int end;
	VkAccelerationStructureGeometryKHR geometry = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
	geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	geometry.geometry.instances.data.deviceAddress = BufferAddress( instanceBuffer );
	VkAccelerationStructureBuildGeometryInfoKHR build = BuildInfo( VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &geometry );
	build.dstAccelerationStructure = tlas.handle;
	build.scratchData.deviceAddress = scratchAddress;
	VkAccelerationStructureBuildRangeInfoKHR range = {};
	range.primitiveCount = instances.Count();
	const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
	cmdBuildAcceleration( command, 1, &build, &ranges );
	VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
	vkCmdPipelineBarrier( command, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL );
	end = Timestamp( command );
	Submit( command );
	Wait();
	timings.sceneBuildMs += TimestampMs( start, end );
	hardwareVertices.Purge();
}

void CReSTIRVulkanDevice::Impl::UploadTextures()
{
	VkSamplerCreateInfo sampler = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
	sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	Check( vkCreateSampler( device, &sampler, NULL, &textureSampler ), "vkCreateSampler" );
	FOR_EACH_VEC( images, i )
	{
		ReSTIRImage &image = images[i];
		VkImageViewCreateInfo view = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		view.image = image.handle;
		view.viewType = VK_IMAGE_VIEW_TYPE_2D;
		view.format = image.Format();
		view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		view.subresourceRange.levelCount = view.subresourceRange.layerCount = 1;
		Check( vkCreateImageView( device, &view, NULL, &image.view ), "vkCreateImageView" );
		unsigned char opaqueTexel = 255;
		const unsigned char *texels = scene->textures.Count() ? scene->textures[i].texels.Base() : &opaqueTexel;
		const VkDeviceSize rowBytes = (VkDeviceSize)image.width * image.channels;
		unsigned int rowsPerChunk = (unsigned int)( RESTIR_STAGING_BYTES / rowBytes );
		for ( unsigned int firstRow = 0; firstRow < image.height; )
		{
			Wait();
			unsigned int rows = MIN( image.height - firstRow, rowsPerChunk );
			memcpy( mappedStaging, texels + (VkDeviceSize)firstRow * rowBytes, (size_t)( rows * rowBytes ) );
			if ( !stagingCoherent )
			{
				VkMappedMemoryRange range = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
				range.memory = stagingMemory;
				range.size = VK_WHOLE_SIZE;
				Check( vkFlushMappedMemoryRanges( device, 1, &range ), "vkFlushMappedMemoryRanges(coverage)" );
			}
			VkCommandBuffer command = BeginCommands();
			VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
			barrier.image = image.handle;
			barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.subresourceRange = view.subresourceRange;
			barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			if ( !firstRow )
				vkCmdPipelineBarrier( command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier );
			VkBufferImageCopy copy = {};
			copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			copy.imageSubresource.layerCount = 1;
			copy.imageOffset.y = firstRow;
			copy.imageExtent.width = image.width;
			copy.imageExtent.height = rows;
			copy.imageExtent.depth = 1;
			vkCmdCopyBufferToImage( command, staging, image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy );
			firstRow += rows;
			if ( firstRow == image.height )
			{
				barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
				vkCmdPipelineBarrier( command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier );
			}
			Submit( command );
		}
		ReportProgress( "textures-albedo", (unsigned int)i + 1, (unsigned int)images.Count() );
	}
}

// Device face copy with firstReservoir assigned; returns the reservoir count.
static uint64_t AssignReservoirs( const CReSTIRVulkanDevice::Impl &gpu, const ReSTIRScene &scene, CUtlVector<ReSTIRGpuFace> &faces )
{
	faces.CopyArray( scene.faces.Base(), scene.faces.Count() );
	uint64_t reservoirCount = 0;
	FOR_EACH_VEC( faces, i )
	{
		faces[i].firstReservoir = (int)reservoirCount;
		reservoirCount += (uint64_t)faces[i].numSamples * faces[i].numStyles;
		if ( reservoirCount > INT_MAX )
			gpu.Fail( "reservoir indexing exceeds signed 32-bit range" );
	}
	return reservoirCount;
}

bool CReSTIRVulkanDevice::UpdateFaceStyles( const ReSTIRScene &scene )
{
	Impl &gpu = *m_pImpl;
	if ( gpu.scene != &scene )
		gpu.Fail( "UpdateFaceStyles requires the uploaded scene" );
	CUtlVector<ReSTIRGpuFace> faces;
	const uint64_t reservoirCount = AssignReservoirs( gpu, scene, faces );
	if ( reservoirCount > gpu.push.numReservoirs )
		gpu.Fail( "face style update grew the reservoir count" );
	gpu.uploadedFaces.CopyArray( faces.Base(), faces.Count() );
	gpu.fullReservoirs = (unsigned int)reservoirCount;
	gpu.push.numReservoirs = (unsigned int)reservoirCount;
	// Rebudget after source-style pruning, before persistent page state exists.
	gpu.Wait();
	for ( int binding = 0; binding < gpu.buffers.Count(); ++binding )
	{
		if ( gpu.buffers[binding].sceneHeap )
			continue;
		vkDestroyBuffer( gpu.device, gpu.buffers[binding].handle, NULL );
		gpu.buffers[binding].handle = VK_NULL_HANDLE;
	}
	vkFreeMemory( gpu.device, gpu.workMemory, NULL );
	gpu.workMemory = VK_NULL_HANDLE;
	for ( int binding = 0; binding < gpu.buffers.Count(); ++binding )
		if ( !gpu.buffers[binding].sceneHeap )
			gpu.RecreateBuffer( binding, gpu.buffers[binding].size );
	gpu.AllocateHeaps();
	gpu.RefreshDescriptorSet();
	gpu.Upload( RESTIR_BIND_FACES, faces.Base(), (VkDeviceSize)faces.Count() * sizeof( ReSTIRGpuFace ) );
	gpu.Wait();
	return true;
}

bool CReSTIRVulkanDevice::Impl::HasSelectedSun() const
{
	return scene && options.shadowMaps && scene->skyLight >= 0 && scene->skyLight < scene->lights.Count() &&
		scene->lights[scene->skyLight].type == emit_skylight &&
		( scene->lights[scene->skyLight].lightFlags & RESTIR_LIGHT_RUNTIME_DIRECT ) != 0;
}

bool CReSTIRVulkanDevice::UploadScene( const ReSTIRScene &scene )
{
	Impl &gpu = *m_pImpl;
	if ( !gpu.device || gpu.scene )
		gpu.Fail( "UploadScene requires an initialized device and no previous scene" );
	gpu.scene = &scene;
	gpu.push.numLights = scene.lights.Count();
	gpu.push.numStyles = scene.sceneStyles.Count();
	gpu.push.numTriangles = scene.triangles.Count();
	gpu.push.numSamples = scene.samples.Count();
	gpu.push.numFaces = scene.faces.Count();
	gpu.push.numLuxels = scene.luxels.Count();
	gpu.push.skyLight = scene.skyLight;
	gpu.push.skyAmbientLight = scene.skyAmbientLight;
	gpu.skyEnvironment = scene.skyEnvironment.Count() == RESTIR_SKY_ENV_WIDTH * RESTIR_SKY_ENV_HEIGHT && scene.skyAmbientLight >= 0;
	gpu.push.flags = gpu.BaseFlags();
	const bool selectedSun = gpu.HasSelectedSun();
	const bool selectedVisibility = gpu.options.shadowMaps && scene.shadowLights.Count() != 0;
	if ( selectedVisibility && scene.sunVisibilityOrigins.Count() != scene.luxels.Count() )
		gpu.Fail( "selected local/sun visibility origins must match the geometric luxel count" );
	// The baked sun visibility caps the runtime sun, whose PCSS cone is never smaller than
	// r_shadowmap_sun_angle (default SHADOWMAP_DEFAULT_SUN_ANGULAR_RADIUS). An authored SunSpreadAngle 0 would trace a
	// single ray per luxel, and through alpha-tested foliage that cap becomes per-luxel 0/1 noise under a soft runtime
	// shadow. The manifest keeps the authored radius.
	gpu.push.shadowSunAngularRadius =
		selectedSun ? DEG2RAD( MAX( scene.shadowSunAngularRadius, SHADOWMAP_DEFAULT_SUN_ANGULAR_RADIUS ) ) : 0.0f;
	for ( int axis = 0; axis < 3; ++axis )
	{
		gpu.push.worldMins[axis] = scene.worldMins[axis];
		gpu.push.worldMaxs[axis] = scene.worldMaxs[axis];
	}
	CUtlVector<ReSTIRGpuFace> faces;
	const uint64_t reservoirCount = AssignReservoirs( gpu, scene, faces );
	gpu.uploadedFaces.CopyArray( faces.Base(), faces.Count() );
	gpu.fullReservoirs = (unsigned int)reservoirCount;
	gpu.receiverPageReservoirs = gpu.fullReservoirs;
	gpu.push.numReservoirs = (unsigned int)reservoirCount;
	while ( gpu.paddedTriangles < (unsigned int)scene.triangles.Count() )
	{
		if ( gpu.paddedTriangles > 0x40000000u )
			gpu.Fail( "triangle sort count exceeds 32-bit range" );
		gpu.paddedTriangles <<= 1;
	}
	const bool shadowSplit = gpu.options.shadowMaps && scene.shadowLights.Count() != 0;
	VkDeviceSize sizes[RESTIR_BIND_COVERAGE] =
	{
		(VkDeviceSize)scene.triangles.Count() * sizeof( ReSTIRGpuTriangle ),
		(VkDeviceSize)scene.materials.Count() * sizeof( ReSTIRGpuMaterial ),
		(VkDeviceSize)scene.lights.Count() * sizeof( ReSTIRGpuLight ),
		(VkDeviceSize)faces.Count() * sizeof( ReSTIRGpuFace ),
		(VkDeviceSize)scene.samples.Count() * sizeof( ReSTIRGpuSample ),
		(VkDeviceSize)scene.luxels.Count() * sizeof( ReSTIRGpuLuxel ),
		(VkDeviceSize)( scene.faceNeighbors.Count() + scene.dfaceToFace.Count() ) * sizeof( int ),
		(VkDeviceSize)scene.luxels.Count() * sizeof( int ),
		(VkDeviceSize)scene.samples.Count() * sizeof( float ) * 4,
		gpu.skyEnvironment ? (VkDeviceSize)scene.skyEnvironment.Count() * sizeof( Vector4D ) : 16,
		(VkDeviceSize)scene.triangles.Count() * sizeof( Vector4D ),
		reservoirCount * RESTIR_MAX_CHANNELS * sizeof( float ) * 4,
		(VkDeviceSize)scene.numOutputValues * sizeof( float ) * 4,
		(VkDeviceSize)scene.luxels.Count() * sizeof( unsigned int ),
		( (VkDeviceSize)scene.numOutputValues + (VkDeviceSize)faces.Count() * RESTIR_MAX_FACE_STYLES ) * sizeof( float ) * 4,
		RESTIR_STAGING_BYTES, RESTIR_STAGING_BYTES,
		gpu.hardware || !scene.triangles.Count() ? 16 : ( (VkDeviceSize)scene.triangles.Count() * 2 - 1 ) * sizeof( ReSTIRBvhNode ),
		gpu.hardware ? 16 : (VkDeviceSize)scene.triangles.Count() * sizeof( unsigned int ),
		gpu.hardware ? 16 : (VkDeviceSize)gpu.paddedTriangles * 2 * sizeof( unsigned int ) * 2,
		NUMVERTEXNORMALS * sizeof( float ) * 4,
		16,
		(VkDeviceSize)scene.sceneStyles.Count() * sizeof( int ),
		(VkDeviceSize)scene.emitterTriangles.Count() * sizeof( ReSTIRGpuEmitterTriangle ),
		(VkDeviceSize)scene.styleLights.Count() * sizeof( int ),
		shadowSplit ? reservoirCount * RESTIR_MAX_CHANNELS * sizeof( float ) * 4 : 16,
		shadowSplit ? (VkDeviceSize)scene.numOutputValues * sizeof( float ) * 4 : 16,
		selectedVisibility ? (VkDeviceSize)scene.luxels.Count() * sizeof( Vector4D ) : 16,
		selectedSun ? (VkDeviceSize)scene.luxels.Count() * sizeof( float ) : 16,
		(VkDeviceSize)scene.shadowLights.Count() * sizeof( Vector4D ),
		(VkDeviceSize)scene.samples.Count() * sizeof( float ) * 4,
		(VkDeviceSize)scene.samples.Count() * sizeof( Vector4D )
	};
	COMPILE_TIME_ASSERT( sizeof( Vector4D ) == 16 );
	for ( int binding = 0; binding < RESTIR_BIND_COVERAGE; ++binding )
	{
		if ( sizes[binding] > gpu.properties.limits.maxStorageBufferRange )
			gpu.Fail( "scene buffer exceeds maxStorageBufferRange" );
		// Scene-heap buffers survive ReallocateForReconstruct (the work heap is released after transport); the sky
		// environment is read by the post-bake services (points, ambient cubes, probes) as well.
		bool sceneHeap = !gpu.IsPagedBinding( binding ) &&
			( binding <= RESTIR_BIND_PROP_EXITANCE || binding >= RESTIR_BIND_ANORMS ||
				( binding >= RESTIR_BIND_BVH_NODES && binding <= RESTIR_BIND_BVH_SCRATCH ) );
		gpu.AddBuffer( sizes[binding], sceneHeap );
	}
	int imageCount = MAX( 1, scene.textures.Count() );
	if ( (unsigned int)imageCount > gpu.properties.limits.maxPerStageDescriptorSamplers || (unsigned int)imageCount > gpu.properties.limits.maxDescriptorSetSampledImages )
		gpu.Fail( "scene texture count exceeds GPU descriptor limits" );
	for ( int i = 0; i < imageCount; ++i )
	{
		ReSTIRImage image;
		image.width = scene.textures.Count() ? scene.textures[i].width : 1;
		image.height = scene.textures.Count() ? scene.textures[i].height : 1;
		image.channels = scene.textures.Count() ? scene.textures[i].channels : 1;
		if ( !image.width || !image.height || ( image.channels != 1 && image.channels != 4 ) || image.width > gpu.properties.limits.maxImageDimension2D || image.height > gpu.properties.limits.maxImageDimension2D ||
			( scene.textures.Count() && (VkDeviceSize)scene.textures[i].texels.Count() != (VkDeviceSize)image.width * image.height * image.channels ) )
			gpu.Fail( "invalid scene texture dimensions or texel count" );
		VkImageCreateInfo create = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		create.imageType = VK_IMAGE_TYPE_2D;
		create.format = image.Format();
		create.extent.width = image.width;
		create.extent.height = image.height;
		create.extent.depth = 1;
		create.mipLevels = create.arrayLayers = 1;
		create.samples = VK_SAMPLE_COUNT_1_BIT;
		create.tiling = VK_IMAGE_TILING_OPTIMAL;
		create.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		gpu.Check( vkCreateImage( gpu.device, &create, NULL, &image.handle ), "vkCreateImage(coverage)" );
		vkGetImageMemoryRequirements( gpu.device, image.handle, &image.requirements );
		gpu.images.AddToTail( image );
	}
	if ( gpu.hardware )
		gpu.PlanAcceleration();
	gpu.AllocateHeaps();
	gpu.Upload( RESTIR_BIND_TRIANGLES, scene.triangles.Base(), sizes[RESTIR_BIND_TRIANGLES] );
	gpu.Upload( RESTIR_BIND_MATERIALS, scene.materials.Base(), sizes[RESTIR_BIND_MATERIALS] );
	gpu.Upload( RESTIR_BIND_LIGHTS, scene.lights.Base(), sizes[RESTIR_BIND_LIGHTS] );
	gpu.Upload( RESTIR_BIND_FACES, faces.Base(), sizes[RESTIR_BIND_FACES] );
	// Samples, luxels and selected origins are uploaded per face page by BakeLightmaps.
	CUtlVector<float> previousIrradiance;
	previousIrradiance.SetCount( scene.samples.Count() * 4 );
	memset( previousIrradiance.Base(), 0, previousIrradiance.Count() * sizeof( float ) );
	gpu.Upload( RESTIR_BIND_PREVIOUS_IRRADIANCE, previousIrradiance.Base(), sizes[RESTIR_BIND_PREVIOUS_IRRADIANCE] );
	CUtlVector<Vector4D> samplePositions;
	samplePositions.SetCount( scene.samples.Count() );
	FOR_EACH_VEC( scene.samples, i )
		memcpy( &samplePositions[i], scene.samples[i].position, sizeof( Vector4D ) );
	gpu.Upload( RESTIR_BIND_SAMPLE_POSITIONS, samplePositions.Base(), sizes[RESTIR_BIND_SAMPLE_POSITIONS] );
	// Derive this compact source buffer from the exact canonical manifest, not
	// transport GPU indices. Paired equality already compares every source byte.
	CUtlVector<Vector4D> sources;
	for ( int first = 0; first < scene.shadowLights.Count(); )
	{
		const int count = MIN( scene.shadowLights.Count() - first, (int)( RESTIR_STAGING_BYTES / sizeof( Vector4D ) ) );
		sources.SetCount( count );
		for ( int i = 0; i < count; ++i )
		{
			const ShadowMapLightDisk &selected = scene.shadowLights[first + i];
			const bool sun = selected.light.type == emit_skylight;
			if ( !selected.light.origin.IsValid() || ( !sun &&
				( ( selected.light.type != emit_point && selected.light.type != emit_spotlight ) ||
					!ShadowMap_IsFiniteFloat( selected.shadowSourceRadius ) || selected.shadowSourceRadius < 0.0f ) ) )
				gpu.Fail( "selected visibility source has invalid local type, origin or radius" );
			sources[i].Init( selected.light.origin.x, selected.light.origin.y, selected.light.origin.z,
				sun ? -1.0f : selected.shadowSourceRadius );
		}
		gpu.Upload( RESTIR_BIND_SELECTED_SOURCES, sources.Base(), (VkDeviceSize)count * sizeof( Vector4D ),
			(VkDeviceSize)first * sizeof( Vector4D ) );
		first += count;
	}
	if ( !scene.shadowLights.Count() )
	{
		const float blockedSource[4] = { 0, 0, 0, -1 };
		gpu.Upload( RESTIR_BIND_SELECTED_SOURCES, blockedSource, sizeof( blockedSource ) );
	}
	gpu.Upload( RESTIR_BIND_FACE_NEIGHBORS, scene.faceNeighbors.Base(), (VkDeviceSize)scene.faceNeighbors.Count() * sizeof( int ) );
	gpu.Upload( RESTIR_BIND_FACE_NEIGHBORS, scene.dfaceToFace.Base(), (VkDeviceSize)scene.dfaceToFace.Count() * sizeof( int ), (VkDeviceSize)scene.faceNeighbors.Count() * sizeof( int ) );
	CUtlVector<int> cellSamples;
	cellSamples.SetCount( scene.luxels.Count() );
	FOR_EACH_VEC( cellSamples, i )
		cellSamples[i] = -1;
	FOR_EACH_VEC( scene.samples, i )
	{
		const ReSTIRGpuSample &sample = scene.samples[i];
		const ReSTIRGpuFace &face = faces[sample.face];
		if ( sample.s >= 0 && sample.s < face.luxelW && sample.t >= 0 && sample.t < face.luxelH )
			cellSamples[face.firstLuxel + sample.s + sample.t * face.luxelW] = i;
	}
	gpu.Upload( RESTIR_BIND_CELL_SAMPLES, cellSamples.Base(), sizes[RESTIR_BIND_CELL_SAMPLES] );
	float normals[NUMVERTEXNORMALS][4];
	for ( int i = 0; i < NUMVERTEXNORMALS; ++i )
	{
		normals[i][0] = g_anorms[i].x;
		normals[i][1] = g_anorms[i].y;
		normals[i][2] = g_anorms[i].z;
		normals[i][3] = 0;
	}
	gpu.Upload( RESTIR_BIND_ANORMS, normals, sizeof( normals ) );
	gpu.Upload( RESTIR_BIND_SCENE_STYLES, scene.sceneStyles.Base(), sizes[RESTIR_BIND_SCENE_STYLES] );
	gpu.Upload( RESTIR_BIND_EMITTER_TRIS, scene.emitterTriangles.Base(), sizes[RESTIR_BIND_EMITTER_TRIS] );
	gpu.Upload( RESTIR_BIND_STYLE_LIGHTS, scene.styleLights.Base(), sizes[RESTIR_BIND_STYLE_LIGHTS] );
	if ( gpu.skyEnvironment )
		gpu.Upload( RESTIR_BIND_SKY_ENVIRONMENT, scene.skyEnvironment.Base(), sizes[RESTIR_BIND_SKY_ENVIRONMENT] );
	gpu.UploadTextures();
	if ( gpu.hardware )
	{
		gpu.Upload( RESTIR_BIND_HW_PRIM_MAP, gpu.hardwarePrimitiveMap.Base(), (VkDeviceSize)gpu.hardwarePrimitiveMap.Count() * sizeof( unsigned int ) );
		gpu.BuildAcceleration();
	}
	gpu.CreateDescriptorsAndPipelines();
	gpu.Wait();
	if ( !gpu.hardware && scene.triangles.Count() )
	{
		const double sceneStart = Plat_FloatTime();
		gpu.push.iteration = 0;
		SubmitSceneDispatch( gpu, RESTIR_PIPE_MORTON, gpu.paddedTriangles, 0 );
		for ( unsigned int logK = 1; logK < 32 && ( 1u << logK ) <= gpu.paddedTriangles; ++logK )
		{
			unsigned int k = 1u << logK;
			gpu.push.iteration = logK;
			for ( unsigned int j = k / 2; j; j /= 2 )
				SubmitSceneDispatch( gpu, RESTIR_PIPE_SORT, gpu.paddedTriangles, j );
		}
		gpu.push.iteration = 0;
		SubmitSceneDispatch( gpu, RESTIR_PIPE_HIERARCHY, scene.triangles.Count(), 0 );
		SubmitSceneDispatch( gpu, RESTIR_PIPE_REFIT, scene.triangles.Count(), 0 );
		gpu.timings.sceneBuildMs = ( Plat_FloatTime() - sceneStart ) * 1000.0;
	}
	return true;
}
