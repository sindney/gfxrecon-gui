# Extend the pinned D3D12 dump writer so every dumped resource carries the identity the
# shared inspectors need to decode its bytes: format, extent, row pitch and, for buffers,
# the capture GPU VA, byte size and element stride. The pinned source is never edited; a
# patched copy is generated into the build directory and configuration fails when the
# pinned text no longer matches.
function(gfx_gui_d3d12_dump)
    if(NOT TARGET gfxrecon_decode)
        return()
    endif()
    get_target_property(_sources gfxrecon_decode SOURCES)
    set(_entry "")
    foreach(_file IN LISTS _sources)
        if(_file MATCHES "dx12_dump_resources\\.cpp>?$")
            set(_entry "${_file}")
        endif()
    endforeach()
    if(NOT _entry)
        message(FATAL_ERROR "Pinned D3D12 dump writer is not part of gfxrecon_decode; revalidate the D3D12 dump patch")
    endif()
    # The pinned source list wraps D3D12-only files in a generator expression; the
    # exact entry is still what has to be removed from the target's sources.
    string(REGEX REPLACE "^\\$<[^:>]*:[^:>]*>:" "" _original "${_entry}")
    string(REGEX REPLACE ">$" "" _original "${_original}")
    if(NOT EXISTS "${_original}")
        message(FATAL_ERROR "Pinned D3D12 dump writer path could not be resolved from: ${_entry}")
    endif()
    file(READ "${_original}" _source)

    macro(_gfx_d3d12_replace _find _replace)
        string(FIND "${_source}" "${_find}" _at)
        if(_at LESS 0)
            message(FATAL_ERROR "Pinned D3D12 dump writer no longer matches: ${_find}")
        endif()
        string(REPLACE "${_find}" "${_replace}" _source "${_source}")
    endmacro()

    # Resource identity. DepthOrArraySize is the depth of a 3D texture and the array size otherwise.
    _gfx_d3d12_replace("    jdata[\"dimension\"]  = resource_data->desc.Dimension;" [==[    jdata["dimension"]  = resource_data->desc.Dimension;

    // GUI: the shared inspectors decode the dumped bytes from this identity.
    const bool gui_is_3d = resource_data->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    jdata["format"]       = util::ToString(resource_data->desc.Format);
    jdata["width"]        = resource_data->desc.Width;
    jdata["height"]       = resource_data->desc.Height;
    jdata["depth"]        = gui_is_3d ? resource_data->desc.DepthOrArraySize : 1;
    jdata["mip_levels"]   = resource_data->desc.MipLevels;
    jdata["array_size"]   = gui_is_3d ? 1 : resource_data->desc.DepthOrArraySize;
    jdata["sample_count"] = resource_data->desc.SampleDesc.Count;
    if (resource_data->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        jdata["size_in_bytes"] = resource_data->desc.Width;
    }
    if (!resource_data->subresource_indices.empty() && !resource_data->footprints.empty())
    {
        jdata["row_pitch"] = resource_data->footprints[resource_data->subresource_indices.front()].Footprint.RowPitch;
    }]==])

    # Per-subresource copy footprint. The payload holds unpadded rows, so only its final row is short.
    _gfx_d3d12_replace("        jdata_sub[\"size\"]   = size;" [==[        jdata_sub["size"]   = size;

        // GUI: per-subresource copy footprint; the final row of the payload is unpadded.
        if (resource_data->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && sub_index < resource_data->footprints.size())
        {
            const auto& gui_footprint = resource_data->footprints[sub_index].Footprint;
            jdata_sub["row_pitch"] = gui_footprint.RowPitch;
            jdata_sub["width"]     = gui_footprint.Width;
            jdata_sub["height"]    = gui_footprint.Height;
            jdata_sub["depth"]     = gui_footprint.Depth;
            jdata_sub["format"]    = util::ToString(gui_footprint.Format);
        }]==])

    # A buffer reached through a descriptor view records the capture GPU VA of its dumped range.
    _gfx_d3d12_replace("    CopyResourceDataPtr copy_resource_data(new CopyResourceData());" [==[    CopyResourceDataPtr copy_resource_data(new CopyResourceData());

    // GUI: a buffer reached through a descriptor keeps the capture GPU VA of its dumped range.
    {
        auto gui_resource_info = get_object_info_func_(source_resource_id);
        if (gui_resource_info != nullptr && gui_resource_info->object != nullptr && gui_resource_info->extra_info != nullptr &&
            gui_resource_info->extra_info->extra_info_type == D3D12ResourceInfo::kType &&
            reinterpret_cast<ID3D12Resource*>(gui_resource_info->object)->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            const auto gui_address = static_cast<D3D12ResourceInfo*>(gui_resource_info->extra_info.get())->capture_address_;
            if (gui_address != 0)
            {
                active_delegate_->WriteSingleData(json_path, "buffer_location", gui_address + source_offset);
            }
        }
    }]==])

    # Buffer-view identity: vertex stride, index format and structured-buffer stride.
    _gfx_d3d12_replace("                json_path.emplace_back(\"vertices\", json_index);" [==[                json_path.emplace_back("vertices", json_index);
                active_delegate_->WriteSingleData(json_path, "stride_in_bytes", view.StrideInBytes);]==])
    _gfx_d3d12_replace("            json_path.emplace_back(\"index\", format::kNoneIndex);" [==[            json_path.emplace_back("index", format::kNoneIndex);
            active_delegate_->WriteSingleData(json_path, "index_format", util::ToString(index_buffer_view->Format));
            if (index_buffer_view->Format == DXGI_FORMAT_R16_UINT)
            {
                active_delegate_->WriteSingleData(json_path, "stride_in_bytes", 2);
            }
            else if (index_buffer_view->Format == DXGI_FORMAT_R32_UINT)
            {
                active_delegate_->WriteSingleData(json_path, "stride_in_bytes", 4);
            }]==])
    _gfx_d3d12_replace("                const auto& desc   = info_entry->second.srv.desc;" [==[                const auto& desc   = info_entry->second.srv.desc;
                active_delegate_->WriteSingleData(json_path_sub, "view_format", util::ToString(desc.Format));
                if (desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
                {
                    active_delegate_->WriteSingleData(json_path_sub, "stride_in_bytes", desc.Buffer.StructureByteStride);
                }]==])
    _gfx_d3d12_replace("                const auto& desc   = info_entry->second.uav.desc;" [==[                const auto& desc   = info_entry->second.uav.desc;
                active_delegate_->WriteSingleData(json_path_sub, "view_format", util::ToString(desc.Format));
                if (desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
                {
                    active_delegate_->WriteSingleData(json_path_sub, "stride_in_bytes", desc.Buffer.StructureByteStride);
                }]==])

    # Name each binding separately even when multiple slices share a resource and subresource.
    _gfx_d3d12_replace("    WriteResource(*jdata_node, prefix_file_name, resource_data, modifiableResources);" [==[    for (const auto& element : resource_data->json_path)
    {
        prefix_file_name += "_" + element.first + "_" + std::to_string(element.second);
    }
    WriteResource(*jdata_node, prefix_file_name, resource_data, modifiableResources);]==])
    _gfx_d3d12_replace("            for (const auto& view : *vertex_buffer_views)" [==[            for (uint32_t slot = 0; slot < vertex_buffer_views->size(); ++slot)]==])
    _gfx_d3d12_replace("                json_path.emplace_back(\"vertices\", json_index);" [==[                const auto& view = (*vertex_buffer_views)[slot];
                if (view.BufferLocation == 0 || view.SizeInBytes == 0) continue;
                json_path.emplace_back("vertices", json_index);
                active_delegate_->WriteSingleData(json_path, "input_slot", static_cast<uint64_t>(slot));
                active_delegate_->WriteSingleData(json_path, "view_size", static_cast<uint64_t>(view.SizeInBytes));]==])
    _gfx_d3d12_replace("            CopyDrawCallResourceByGPUVA(queue_object_info,\n                                        front_command_list_ids,\n                                        index_buffer_view->BufferLocation," [==[            active_delegate_->WriteSingleData(json_path, "view_size", static_cast<uint64_t>(index_buffer_view->SizeInBytes));
            CopyDrawCallResourceByGPUVA(queue_object_info,
                                        front_command_list_ids,
                                        index_buffer_view->BufferLocation,]==])
    _gfx_d3d12_replace("                switch (info.desc.ViewDimension)" [==[                active_delegate_->WriteSingleData(json_path, "attachment_slot", static_cast<uint64_t>(i));
                if (!info.is_desc_null) active_delegate_->WriteSingleData(json_path, "view_format", util::ToString(info.desc.Format));
                switch (info.desc.ViewDimension)]==])
    _gfx_d3d12_replace("                    CopyDrawCallResourceBySubresource(queue_object_info,\n                                                      front_command_list_ids,\n                                                      info.resource_id,\n                                                      0," [==[                    if (!info.is_desc_null) active_delegate_->WriteSingleData(json_path, "view_format", util::ToString(info.desc.Format));
                    CopyDrawCallResourceBySubresource(queue_object_info,
                                                      front_command_list_ids,
                                                      info.resource_id,
                                                      0,]==])
    _gfx_d3d12_replace("    uint32_t heap_index = root_heap_index;" [==[    if (root_heap_index >= heap_info->descriptor_count) return;
    num_descriptors = std::min(num_descriptors, heap_info->descriptor_count - root_heap_index);
    uint32_t heap_index = root_heap_index;]==])
    _gfx_d3d12_replace("json_path_sub.emplace_back(\"descs\", json_index);" [==[json_path_sub.emplace_back("descs", i);
                active_delegate_->WriteSingleData(json_path_sub, "descriptor_index", static_cast<uint64_t>(i));]==])
    _gfx_d3d12_replace("                            uint32_t table_index     = 0;\n                            uint32_t root_heap_index = table_heap_index;" [==[                            uint64_t next_range_offset = 0;]==])
    _gfx_d3d12_replace([==[                                if (table_index > 0)
                                {
                                    root_heap_index +=
                                        param.second.root_signature_descriptor_tables[table_index - 1].NumDescriptors;
                                }
                                json_path_sub = json_path;
                                json_path_sub.emplace_back("tables", di);]==] [==[                                const uint64_t range_offset = table.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                                    ? next_range_offset : table.OffsetInDescriptorsFromTableStart;
                                next_range_offset = range_offset + table.NumDescriptors;
                                const uint64_t absolute_index = table_heap_index + range_offset;
                                json_path_sub = json_path;
                                json_path_sub.emplace_back("tables", di);
                                active_delegate_->WriteSingleData(json_path_sub, "range_index", static_cast<uint64_t>(di));
                                if (absolute_index >= heap_extra_info->descriptor_count) { ++di; continue; }
                                const auto root_heap_index = static_cast<uint32_t>(absolute_index);]==])
    _gfx_d3d12_replace([==[                        auto size = desc.Buffer.StructureByteStride;
                        if (size == 0)
                        {
                            size = graphics::dx12::GetSubresourcePixelByteSize(desc.Format);
                        }
                        offset = desc.Buffer.FirstElement * size;
                        size   = desc.Buffer.NumElements * size;]==] [==[                        uint64_t element_size = desc.Buffer.StructureByteStride;
                        if (!element_size) element_size = graphics::dx12::GetSubresourcePixelByteSize(desc.Format);
                        if (!element_size && (desc.Buffer.Flags & 1u)) element_size = 4; // RAW buffers are DWORD addressed.
                        if (!element_size || !desc.Buffer.NumElements || desc.Buffer.FirstElement > UINT64_MAX / element_size) continue;
                        offset = desc.Buffer.FirstElement * element_size;
                        size = desc.Buffer.NumElements * element_size;]==])
    _gfx_d3d12_replace([==[                        auto size = graphics::dx12::GetSubresourcePixelByteSize(info.desc.Format);
                        offset    = info.desc.Buffer.FirstElement * size;
                        size      = info.desc.Buffer.NumElements * size;]==] [==[                        const uint64_t element_size = graphics::dx12::GetSubresourcePixelByteSize(info.desc.Format);
                        if (!element_size || !info.desc.Buffer.NumElements || info.desc.Buffer.FirstElement > UINT64_MAX / element_size) continue;
                        offset = info.desc.Buffer.FirstElement * element_size;
                        size = info.desc.Buffer.NumElements * element_size;]==])
    _gfx_d3d12_replace("    CopyDrawCallResource(\n        queue_object_info, front_command_list_ids, source_resource_id, source_offset, source_size, copy_resource_data);" [==[    const auto* gui_source = get_object_info_func_(source_resource_id);
    if (gui_source && gui_source->object)
    {
        const auto desc = reinterpret_cast<ID3D12Resource*>(gui_source->object)->GetDesc();
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            (source_offset >= desc.Width || source_size > desc.Width - source_offset)) return false;
    }
    CopyDrawCallResource(
        queue_object_info, front_command_list_ids, source_resource_id, source_offset, source_size, copy_resource_data);]==])

    set(_overlay "${CMAKE_BINARY_DIR}/gui_d3d12_include")
    file(READ "${PROJECT_SOURCE_DIR}/framework/decode/dx12_pre_process_consumer.h" _preprocess)
    set(_writer "${_source}")
    set(_source "${_preprocess}")
    _gfx_d3d12_replace([==[                it->second.current_captured_vertex_buffer_views.resize(NumViews);
                auto views = pViews->GetMetaStructPointer();
                for (uint32_t i = 0; i < NumViews; ++i)
                {
                    it->second.current_captured_vertex_buffer_views[i] = *(views[i].decoded_value);
                }]==] [==[                if (StartSlot > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
                    NumViews > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot) return;
                auto& state = it->second.current_captured_vertex_buffer_views;
                if (state.size() < StartSlot + NumViews) state.resize(StartSlot + NumViews);
                const auto views = pViews->GetMetaStructPointer();
                for (uint32_t i = 0; i < NumViews; ++i)
                    state[StartSlot + i] = views && views[i].decoded_value ? *views[i].decoded_value : D3D12_VERTEX_BUFFER_VIEW{};]==])
    file(WRITE "${_overlay}/decode/dx12_pre_process_consumer.h" "${_source}")
    target_include_directories(gfxrecon_decode BEFORE PRIVATE "${_overlay}")
    target_include_directories(gfxrecon-replay BEFORE PRIVATE "${_overlay}")
    set(_source "${_writer}")
    file(WRITE "${CMAKE_BINARY_DIR}/gui_dx12_dump_resources.cpp" "${_source}")
    list(REMOVE_ITEM _sources "${_entry}")
    set(_consumer "${PROJECT_SOURCE_DIR}/framework/decode/dx12_replay_consumer_base.cpp")
    file(READ "${_consumer}" _source)
    _gfx_d3d12_replace("            SetDebugMsgFilter(options_.DeniedDebugMessages, options_.AllowedDebugMessages);" [==[            SetDebugMsgFilter(options_.DeniedDebugMessages, options_.AllowedDebugMessages);
            if (options_.enable_validation_layer) GFXRECON_LOG_INFO("D3D12 validation: info queue ready");]==])
    _gfx_d3d12_replace("    auto   message_number = info_queue_->GetNumStoredMessagesAllowedByRetrievalFilters(DXGI_DEBUG_ALL);" [==[    if (info_queue_->GetNumMessagesDiscardedByMessageCountLimit(DXGI_DEBUG_ALL) > 0)
        GFXRECON_LOG_WARNING_ONCE("D3D12 validation: info queue dropped messages");
    auto   message_number = info_queue_->GetNumStoredMessagesAllowedByRetrievalFilters(DXGI_DEBUG_ALL);]==])
    _gfx_d3d12_replace("        info_queue_->GetMessage(DXGI_DEBUG_ALL, i, NULL, &message_length);" [==[        if (FAILED(info_queue_->GetMessage(DXGI_DEBUG_ALL, i, NULL, &message_length)) || !message_length)
        {
            GFXRECON_LOG_WARNING_ONCE("D3D12 validation: info queue dropped messages");
            continue;
        }]==])
    _gfx_d3d12_replace("        auto hr      = info_queue_->GetMessage(DXGI_DEBUG_ALL, i, message, &message_length);" [==[        if (FAILED(info_queue_->GetMessage(DXGI_DEBUG_ALL, i, message, &message_length)))
        {
            GFXRECON_LOG_WARNING_ONCE("D3D12 validation: info queue dropped messages");
            continue;
        }]==])
    _gfx_d3d12_replace("void Dx12ReplayConsumerBase::PostReplay()\n{" [==[void Dx12ReplayConsumerBase::PostReplay()
{
    if (options_.enable_validation_layer) ReadDebugMessages();]==])
    file(WRITE "${CMAKE_BINARY_DIR}/gui_dx12_replay_consumer_base.cpp" "${_source}")
    foreach(_file IN LISTS _sources)
        if(_file MATCHES "dx12_replay_consumer_base\\.cpp>?$")
            list(REMOVE_ITEM _sources "${_file}")
            set(_consumer_found TRUE)
        endif()
    endforeach()
    if(NOT _consumer_found)
        message(FATAL_ERROR "Pinned D3D12 replay consumer is not part of gfxrecon_decode")
    endif()
    set_property(TARGET gfxrecon_decode PROPERTY SOURCES "${_sources}")
    target_sources(gfxrecon_decode PRIVATE "${CMAKE_BINARY_DIR}/gui_dx12_dump_resources.cpp"
                   "${CMAKE_BINARY_DIR}/gui_dx12_replay_consumer_base.cpp")
endfunction()
cmake_language(DEFER CALL gfx_gui_d3d12_dump)
