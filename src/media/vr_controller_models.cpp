#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <GL/gl.h>
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#endif
#ifndef GL_COMBINE_RGB
#define GL_COMBINE_RGB 0x8571
#endif
#ifndef GL_COMBINE_ALPHA
#define GL_COMBINE_ALPHA 0x8572
#endif
#ifndef GL_SOURCE0_RGB
#define GL_SOURCE0_RGB 0x8580
#endif
#ifndef GL_SOURCE1_RGB
#define GL_SOURCE1_RGB 0x8581
#endif
#ifndef GL_SOURCE0_ALPHA
#define GL_SOURCE0_ALPHA 0x8588
#endif
#ifndef GL_OPERAND0_RGB
#define GL_OPERAND0_RGB 0x8590
#endif
#ifndef GL_OPERAND1_RGB
#define GL_OPERAND1_RGB 0x8591
#endif
#ifndef GL_OPERAND0_ALPHA
#define GL_OPERAND0_ALPHA 0x8598
#endif
#ifndef GL_PRIMARY_COLOR
#define GL_PRIMARY_COLOR 0x8577
#endif
#ifndef GL_TEXTURE
#define GL_TEXTURE 0x1702
#endif
#ifndef GL_SRC_COLOR
#define GL_SRC_COLOR 0x0300
#endif
#ifndef GL_SRC_ALPHA
#define GL_SRC_ALPHA 0x0302
#endif
#ifndef GL_REPLACE
#define GL_REPLACE 0x1E01
#endif

#define XR_USE_PLATFORM_WIN32
#include <openxr/openxr.h>

#include "media/vr_controller_models.h"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace
{
    using Json = nlohmann::json;

    struct ModelPrimitive
    {
        std::vector<float> positions;
        std::vector<float> texcoords;
        std::vector<uint32_t> indices;
        float base_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        GLuint texture = 0;
        bool opaque_alpha = true;
        bool alpha_blend = false;
        bool alpha_test = false;
        float alpha_cutoff = 0.5f;
    };

    struct ModelMesh
    {
        std::vector<ModelPrimitive> primitives;
    };

    struct ModelNode
    {
        int mesh = -1;
        int animation_index = -1;
        std::vector<int> children;
        float transform[16] = {};
    };

    struct RuntimeControllerModel
    {
        XrRenderModelEXT handle = XR_NULL_HANDLE;
        XrSpace space = XR_NULL_HANDLE;
        int hand = -1;
        XrPosef pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
        bool tracked = false;
        std::vector<ModelMesh> meshes;
        std::vector<ModelNode> nodes;
        std::vector<int> roots;
        std::vector<XrRenderModelNodeStateEXT> node_states;
        std::vector<GLuint> textures;
    };

    XrInstance g_instance = XR_NULL_HANDLE;
    XrSession g_session = XR_NULL_HANDLE;
    std::array<XrPath, 2> g_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
    std::vector<RuntimeControllerModel> g_models;
    int g_manual_hand = -1;
    bool g_enabled = false;
    bool g_dirty = false;
    bool g_logged_empty = false;

    PFN_xrCreateRenderModelEXT g_create_render_model = nullptr;
    PFN_xrDestroyRenderModelEXT g_destroy_render_model = nullptr;
    PFN_xrGetRenderModelPropertiesEXT g_get_render_model_properties = nullptr;
    PFN_xrCreateRenderModelSpaceEXT g_create_render_model_space = nullptr;
    PFN_xrCreateRenderModelAssetEXT g_create_render_model_asset = nullptr;
    PFN_xrDestroyRenderModelAssetEXT g_destroy_render_model_asset = nullptr;
    PFN_xrGetRenderModelAssetDataEXT g_get_render_model_asset_data = nullptr;
    PFN_xrGetRenderModelAssetPropertiesEXT g_get_render_model_asset_properties = nullptr;
    PFN_xrGetRenderModelStateEXT g_get_render_model_state = nullptr;
    PFN_xrEnumerateInteractionRenderModelIdsEXT g_enumerate_interaction_render_model_ids = nullptr;
    PFN_xrGetRenderModelPoseTopLevelUserPathEXT g_get_render_model_user_path = nullptr;

    template <typename T>
    void release_com(T*& value)
    {
        if (value)
        {
            value->Release();
            value = nullptr;
        }
    }

    template <typename T>
    bool load_xr_function(XrInstance instance, const char* name, T* function)
    {
        PFN_xrVoidFunction address = nullptr;
        if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &address)) || !address)
        {
            return false;
        }
        *function = reinterpret_cast<T>(address);
        return true;
    }

    bool load_extension_functions(XrInstance instance)
    {
        return load_xr_function(instance, "xrCreateRenderModelEXT", &g_create_render_model) &&
               load_xr_function(instance, "xrDestroyRenderModelEXT", &g_destroy_render_model) &&
               load_xr_function(instance, "xrGetRenderModelPropertiesEXT", &g_get_render_model_properties) &&
               load_xr_function(instance, "xrCreateRenderModelSpaceEXT", &g_create_render_model_space) &&
               load_xr_function(instance, "xrCreateRenderModelAssetEXT", &g_create_render_model_asset) &&
               load_xr_function(instance, "xrDestroyRenderModelAssetEXT", &g_destroy_render_model_asset) &&
               load_xr_function(instance, "xrGetRenderModelAssetDataEXT", &g_get_render_model_asset_data) &&
               load_xr_function(instance, "xrGetRenderModelAssetPropertiesEXT", &g_get_render_model_asset_properties) &&
               load_xr_function(instance, "xrGetRenderModelStateEXT", &g_get_render_model_state) &&
               load_xr_function(instance, "xrEnumerateInteractionRenderModelIdsEXT",
                                &g_enumerate_interaction_render_model_ids) &&
               load_xr_function(instance, "xrGetRenderModelPoseTopLevelUserPathEXT",
                                &g_get_render_model_user_path);
    }

    float json_float(const Json& value, size_t index, float fallback)
    {
        if (!value.is_array() || index >= value.size() || !value[index].is_number())
        {
            return fallback;
        }
        return value[index].get<float>();
    }

    int json_int(const Json& value, const char* key, int fallback)
    {
        if (!value.is_object() || !value.contains(key) || !value[key].is_number_integer())
        {
            return fallback;
        }
        return value[key].get<int>();
    }

    bool get_buffer_view(const Json& document, const std::vector<uint8_t>& binary,
                         int view_index, const uint8_t** data, size_t* size)
    {
        if (view_index < 0 || !document.contains("bufferViews") ||
            !document["bufferViews"].is_array() ||
            static_cast<size_t>(view_index) >= document["bufferViews"].size())
        {
            return false;
        }

        const Json& view = document["bufferViews"][static_cast<size_t>(view_index)];
        const size_t offset = view.value("byteOffset", size_t{0});
        const size_t length = view.value("byteLength", size_t{0});
        if (offset > binary.size() || length > binary.size() - offset)
        {
            return false;
        }

        *data = binary.data() + offset;
        *size = length;
        return true;
    }

    size_t component_size(int component_type)
    {
        switch (component_type)
        {
            case 5120:
            case 5121: return 1;
            case 5122:
            case 5123: return 2;
            case 5125:
            case 5126: return 4;
            default: return 0;
        }
    }

    float read_component_as_float(const uint8_t* source, int component_type, bool normalized)
    {
        switch (component_type)
        {
            case 5120:
            {
                int8_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                return normalized ? std::max(-1.0f, static_cast<float>(value) / 127.0f)
                                 : static_cast<float>(value);
            }
            case 5121:
            {
                uint8_t value = *source;
                return normalized ? static_cast<float>(value) / 255.0f : static_cast<float>(value);
            }
            case 5122:
            {
                int16_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                return normalized ? std::max(-1.0f, static_cast<float>(value) / 32767.0f)
                                 : static_cast<float>(value);
            }
            case 5123:
            {
                uint16_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                return normalized ? static_cast<float>(value) / 65535.0f : static_cast<float>(value);
            }
            case 5125:
            {
                uint32_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                return static_cast<float>(value);
            }
            case 5126:
            {
                float value = 0.0f;
                std::memcpy(&value, source, sizeof(value));
                return value;
            }
            default: return 0.0f;
        }
    }

    bool read_float_accessor(const Json& document, const std::vector<uint8_t>& binary,
                             int accessor_index, int expected_components,
                             std::vector<float>* values, size_t* element_count)
    {
        if (!document.contains("accessors") || !document["accessors"].is_array() ||
            accessor_index < 0 || static_cast<size_t>(accessor_index) >= document["accessors"].size())
        {
            return false;
        }

        const Json& accessor = document["accessors"][static_cast<size_t>(accessor_index)];
        const int view_index = json_int(accessor, "bufferView", -1);
        const int component_type = json_int(accessor, "componentType", 0);
        const size_t count = accessor.value("count", size_t{0});
        const bool normalized = accessor.value("normalized", false);
        const size_t scalar_size = component_size(component_type);
        if (view_index < 0 || count == 0 || scalar_size == 0 ||
            !accessor.contains("type") || !accessor["type"].is_string())
        {
            return false;
        }

        const std::string type = accessor["type"].get<std::string>();
        const int components = type == "SCALAR" ? 1 :
                              type == "VEC2" ? 2 :
                              type == "VEC3" ? 3 :
                              type == "VEC4" ? 4 : 0;
        if (components != expected_components)
        {
            return false;
        }

        const uint8_t* view_data = nullptr;
        size_t view_size = 0;
        if (!get_buffer_view(document, binary, view_index, &view_data, &view_size))
        {
            return false;
        }

        const size_t accessor_offset = accessor.value("byteOffset", size_t{0});
        const size_t packed_stride = scalar_size * static_cast<size_t>(components);
        const size_t stride = document["bufferViews"][static_cast<size_t>(view_index)].value(
            "byteStride", packed_stride);
        if (stride < packed_stride || accessor_offset > view_size ||
            (count - 1) > (std::numeric_limits<size_t>::max() - accessor_offset) / stride ||
            accessor_offset + (count - 1) * stride > view_size ||
            packed_stride > view_size - accessor_offset - (count - 1) * stride)
        {
            return false;
        }

        values->resize(count * static_cast<size_t>(components));
        for (size_t element = 0; element < count; ++element)
        {
            const uint8_t* source = view_data + accessor_offset + element * stride;
            for (int component = 0; component < components; ++component)
            {
                (*values)[element * static_cast<size_t>(components) + static_cast<size_t>(component)] =
                    read_component_as_float(source + static_cast<size_t>(component) * scalar_size,
                                            component_type, normalized);
            }
        }

        *element_count = count;
        return true;
    }

    bool read_index_accessor(const Json& document, const std::vector<uint8_t>& binary,
                             int accessor_index, std::vector<uint32_t>* indices)
    {
        if (!document.contains("accessors") || !document["accessors"].is_array() ||
            accessor_index < 0 || static_cast<size_t>(accessor_index) >= document["accessors"].size())
        {
            return false;
        }

        const Json& accessor = document["accessors"][static_cast<size_t>(accessor_index)];
        const int view_index = json_int(accessor, "bufferView", -1);
        const int component_type = json_int(accessor, "componentType", 0);
        const size_t count = accessor.value("count", size_t{0});
        const size_t scalar_size = component_size(component_type);
        if (view_index < 0 || count == 0 ||
            (component_type != 5121 && component_type != 5123 && component_type != 5125))
        {
            return false;
        }

        const uint8_t* view_data = nullptr;
        size_t view_size = 0;
        if (!get_buffer_view(document, binary, view_index, &view_data, &view_size))
        {
            return false;
        }

        const size_t accessor_offset = accessor.value("byteOffset", size_t{0});
        const size_t stride = document["bufferViews"][static_cast<size_t>(view_index)].value(
            "byteStride", scalar_size);
        if (stride < scalar_size || accessor_offset > view_size ||
            (count - 1) > (std::numeric_limits<size_t>::max() - accessor_offset) / stride ||
            accessor_offset + (count - 1) * stride > view_size ||
            scalar_size > view_size - accessor_offset - (count - 1) * stride)
        {
            return false;
        }

        indices->resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            const uint8_t* source = view_data + accessor_offset + i * stride;
            if (component_type == 5121)
            {
                (*indices)[i] = static_cast<uint32_t>(*source);
            }
            else if (component_type == 5123)
            {
                uint16_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                (*indices)[i] = value;
            }
            else
            {
                uint32_t value = 0;
                std::memcpy(&value, source, sizeof(value));
                (*indices)[i] = value;
            }
        }
        return true;
    }

    bool decode_base64(const std::string& encoded, std::vector<uint8_t>* decoded)
    {
        static constexpr char alphabet[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::array<int, 256> table = {};
        table.fill(-1);
        for (int i = 0; i < 64; ++i)
        {
            table[static_cast<unsigned char>(alphabet[i])] = i;
        }

        uint32_t accumulator = 0;
        int bits = -8;
        for (unsigned char value : encoded)
        {
            if (value == '=') break;
            const int decoded_value = table[value];
            if (decoded_value < 0) continue;
            accumulator = (accumulator << 6) | static_cast<uint32_t>(decoded_value);
            bits += 6;
            if (bits >= 0)
            {
                decoded->push_back(static_cast<uint8_t>((accumulator >> bits) & 0xffU));
                bits -= 8;
            }
        }
        return !decoded->empty();
    }

    bool create_wic_texture(IWICImagingFactory* factory, const uint8_t* bytes,
                            size_t byte_count, GLuint* texture)
    {
        if (!factory || !bytes || byte_count == 0 || byte_count > MAXDWORD)
        {
            return false;
        }

        IWICStream* stream = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* converter = nullptr;
        bool success = false;

        HRESULT result = factory->CreateStream(&stream);
        if (SUCCEEDED(result))
        {
            result = stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(byte_count));
        }
        if (SUCCEEDED(result))
        {
            result = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
        }
        if (SUCCEEDED(result))
        {
            result = decoder->GetFrame(0, &frame);
        }
        if (SUCCEEDED(result))
        {
            result = factory->CreateFormatConverter(&converter);
        }
        if (SUCCEEDED(result))
        {
            result = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                                           WICBitmapDitherTypeNone, nullptr, 0.0,
                                           WICBitmapPaletteTypeCustom);
        }

        UINT width = 0;
        UINT height = 0;
        if (SUCCEEDED(result)) result = converter->GetSize(&width, &height);
        if (SUCCEEDED(result) && width > 0 && height > 0 &&
            static_cast<uint64_t>(width) * static_cast<uint64_t>(height) <=
                static_cast<uint64_t>(std::numeric_limits<size_t>::max() / 4))
        {
            std::vector<BYTE> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
            result = converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data());
            if (SUCCEEDED(result))
            {
                GLint previous_texture = 0;
                GLint previous_unpack = 4;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
                glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack);
                glGenTextures(1, texture);
                glBindTexture(GL_TEXTURE_2D, *texture);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
                             static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack);
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
                success = *texture != 0;
            }
        }

        release_com(converter);
        release_com(frame);
        release_com(decoder);
        release_com(stream);
        return success;
    }

    std::vector<GLuint> load_images(const Json& document, const std::vector<uint8_t>& binary,
                                    std::vector<GLuint>* owned_textures)
    {
        std::vector<GLuint> image_textures;
        if (!document.contains("images") || !document["images"].is_array())
        {
            return image_textures;
        }

        image_textures.resize(document["images"].size(), 0);
        const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool uninitialize_com = SUCCEEDED(com_result);
        IWICImagingFactory* factory = nullptr;
        const HRESULT factory_result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, reinterpret_cast<void**>(&factory));
        if (FAILED(factory_result))
        {
            if (uninitialize_com) CoUninitialize();
            return image_textures;
        }

        for (size_t index = 0; index < document["images"].size(); ++index)
        {
            const Json& image = document["images"][index];
            const uint8_t* image_bytes = nullptr;
            size_t image_size = 0;
            std::vector<uint8_t> uri_bytes;
            if (image.contains("bufferView") && image["bufferView"].is_number_integer())
            {
                if (!get_buffer_view(document, binary, image["bufferView"].get<int>(),
                                     &image_bytes, &image_size))
                {
                    continue;
                }
            }
            else if (image.contains("uri") && image["uri"].is_string())
            {
                const std::string uri = image["uri"].get<std::string>();
                const size_t comma = uri.find(',');
                if (uri.rfind("data:", 0) != 0 || comma == std::string::npos ||
                    uri.find(";base64", 0) == std::string::npos ||
                    !decode_base64(uri.substr(comma + 1), &uri_bytes))
                {
                    continue;
                }
                image_bytes = uri_bytes.data();
                image_size = uri_bytes.size();
            }

            GLuint texture = 0;
            if (create_wic_texture(factory, image_bytes, image_size, &texture))
            {
                image_textures[index] = texture;
                owned_textures->push_back(texture);
            }
        }

        release_com(factory);
        if (uninitialize_com) CoUninitialize();
        return image_textures;
    }

    bool parse_glb(const std::vector<uint8_t>& glb,
                   const std::vector<XrRenderModelAssetNodePropertiesEXT>& animation_nodes,
                   RuntimeControllerModel* model)
    {
        if (glb.size() < 20)
        {
            return false;
        }

        uint32_t magic = 0;
        uint32_t version = 0;
        uint32_t total_length = 0;
        std::memcpy(&magic, glb.data(), sizeof(magic));
        std::memcpy(&version, glb.data() + 4, sizeof(version));
        std::memcpy(&total_length, glb.data() + 8, sizeof(total_length));
        if (magic != 0x46546c67U || version != 2 || total_length > glb.size())
        {
            return false;
        }

        Json document;
        std::vector<uint8_t> binary;
        size_t offset = 12;
        while (offset + 8 <= total_length)
        {
            uint32_t chunk_length = 0;
            uint32_t chunk_type = 0;
            std::memcpy(&chunk_length, glb.data() + offset, sizeof(chunk_length));
            std::memcpy(&chunk_type, glb.data() + offset + 4, sizeof(chunk_type));
            offset += 8;
            if (chunk_length > total_length - offset)
            {
                return false;
            }

            if (chunk_type == 0x4e4f534aU)
            {
                try
                {
                    document = Json::parse(glb.begin() + static_cast<ptrdiff_t>(offset),
                                           glb.begin() + static_cast<ptrdiff_t>(offset + chunk_length));
                }
                catch (...)
                {
                    return false;
                }
            }
            else if (chunk_type == 0x004e4942U)
            {
                binary.assign(glb.begin() + static_cast<ptrdiff_t>(offset),
                              glb.begin() + static_cast<ptrdiff_t>(offset + chunk_length));
            }
            offset += chunk_length;
        }
        if (!document.is_object() || !document.contains("meshes") || !document["meshes"].is_array())
        {
            return false;
        }

        std::unordered_map<std::string, int> animation_indices;
        for (size_t index = 0; index < animation_nodes.size(); ++index)
        {
            animation_indices.emplace(animation_nodes[index].uniqueName, static_cast<int>(index));
        }

        const std::vector<GLuint> image_textures = load_images(document, binary, &model->textures);
        std::vector<GLuint> texture_sources;
        if (document.contains("textures") && document["textures"].is_array())
        {
            texture_sources.resize(document["textures"].size(), 0);
            for (size_t i = 0; i < document["textures"].size(); ++i)
            {
                const int source = json_int(document["textures"][i], "source", -1);
                if (source >= 0 && static_cast<size_t>(source) < image_textures.size())
                {
                    texture_sources[i] = image_textures[static_cast<size_t>(source)];
                }
            }
        }

        const Json materials = document.value("materials", Json::array());
        model->meshes.resize(document["meshes"].size());
        for (size_t mesh_index = 0; mesh_index < document["meshes"].size(); ++mesh_index)
        {
            const Json& source_mesh = document["meshes"][mesh_index];
            if (!source_mesh.contains("primitives") || !source_mesh["primitives"].is_array())
            {
                continue;
            }

            for (const Json& source_primitive : source_mesh["primitives"])
            {
                if (json_int(source_primitive, "mode", 4) != 4 ||
                    !source_primitive.contains("attributes") ||
                    !source_primitive["attributes"].is_object())
                {
                    continue;
                }

                const int position_accessor = json_int(source_primitive["attributes"], "POSITION", -1);
                ModelPrimitive primitive;
                size_t vertex_count = 0;
                if (!read_float_accessor(document, binary, position_accessor, 3,
                                         &primitive.positions, &vertex_count) || vertex_count == 0)
                {
                    continue;
                }

                const int uv_accessor = json_int(source_primitive["attributes"], "TEXCOORD_0", -1);
                size_t uv_count = 0;
                if (uv_accessor >= 0 &&
                    read_float_accessor(document, binary, uv_accessor, 2, &primitive.texcoords, &uv_count) &&
                    uv_count != vertex_count)
                {
                    primitive.texcoords.clear();
                }

                const int index_accessor = json_int(source_primitive, "indices", -1);
                if (index_accessor >= 0)
                {
                    if (!read_index_accessor(document, binary, index_accessor, &primitive.indices))
                    {
                        continue;
                    }
                }
                else
                {
                    primitive.indices.resize(vertex_count);
                    for (size_t i = 0; i < vertex_count; ++i)
                    {
                        primitive.indices[i] = static_cast<uint32_t>(i);
                    }
                }

                const int material_index = json_int(source_primitive, "material", -1);
                if (material_index >= 0 && static_cast<size_t>(material_index) < materials.size())
                {
                    const Json& material = materials[static_cast<size_t>(material_index)];
                    const Json pbr = material.value("pbrMetallicRoughness", Json::object());
                    if (pbr.contains("baseColorFactor") && pbr["baseColorFactor"].is_array())
                    {
                        for (size_t i = 0; i < 4; ++i)
                        {
                            primitive.base_color[i] = json_float(pbr["baseColorFactor"], i, 1.0f);
                        }
                    }
                    const std::string alpha_mode = material.value("alphaMode", std::string("OPAQUE"));
                    primitive.opaque_alpha = alpha_mode == "OPAQUE";
                    if (primitive.opaque_alpha) primitive.base_color[3] = 1.0f;
                    primitive.alpha_blend = alpha_mode == "BLEND";
                    primitive.alpha_test = alpha_mode == "MASK";
                    primitive.alpha_cutoff = material.value("alphaCutoff", 0.5f);
                    if (pbr.contains("baseColorTexture") && pbr["baseColorTexture"].is_object())
                    {
                        const int texture_index = json_int(pbr["baseColorTexture"], "index", -1);
                        if (texture_index >= 0 && static_cast<size_t>(texture_index) < texture_sources.size() &&
                            primitive.texcoords.size() == vertex_count * 2)
                        {
                            primitive.texture = texture_sources[static_cast<size_t>(texture_index)];
                        }
                    }
                }

                model->meshes[mesh_index].primitives.push_back(std::move(primitive));
            }
        }

        if (!document.contains("nodes") || !document["nodes"].is_array())
        {
            return false;
        }

        model->nodes.resize(document["nodes"].size());
        std::vector<bool> has_parent(document["nodes"].size(), false);
        for (size_t node_index = 0; node_index < document["nodes"].size(); ++node_index)
        {
            const Json& source_node = document["nodes"][node_index];
            ModelNode& node = model->nodes[node_index];
            node.mesh = json_int(source_node, "mesh", -1);
            if (source_node.contains("name") && source_node["name"].is_string())
            {
                const auto animation = animation_indices.find(source_node["name"].get<std::string>());
                if (animation != animation_indices.end()) node.animation_index = animation->second;
            }

            if (source_node.contains("matrix") && source_node["matrix"].is_array() &&
                source_node["matrix"].size() == 16)
            {
                for (size_t i = 0; i < 16; ++i) node.transform[i] = source_node["matrix"][i].get<float>();
            }
            else
            {
                const Json translation = source_node.value("translation", Json::array());
                const Json rotation = source_node.value("rotation", Json::array());
                const Json scale = source_node.value("scale", Json::array());
                const float x = json_float(rotation, 0, 0.0f);
                const float y = json_float(rotation, 1, 0.0f);
                const float z = json_float(rotation, 2, 0.0f);
                const float w = json_float(rotation, 3, 1.0f);
                const float xx = x * x;
                const float yy = y * y;
                const float zz = z * z;
                const float xy = x * y;
                const float xz = x * z;
                const float yz = y * z;
                const float wx = w * x;
                const float wy = w * y;
                const float wz = w * z;
                const float sx = json_float(scale, 0, 1.0f);
                const float sy = json_float(scale, 1, 1.0f);
                const float sz = json_float(scale, 2, 1.0f);
                node.transform[0] = (1.0f - 2.0f * (yy + zz)) * sx;
                node.transform[1] = 2.0f * (xy + wz) * sx;
                node.transform[2] = 2.0f * (xz - wy) * sx;
                node.transform[3] = 0.0f;
                node.transform[4] = 2.0f * (xy - wz) * sy;
                node.transform[5] = (1.0f - 2.0f * (xx + zz)) * sy;
                node.transform[6] = 2.0f * (yz + wx) * sy;
                node.transform[7] = 0.0f;
                node.transform[8] = 2.0f * (xz + wy) * sz;
                node.transform[9] = 2.0f * (yz - wx) * sz;
                node.transform[10] = (1.0f - 2.0f * (xx + yy)) * sz;
                node.transform[11] = 0.0f;
                node.transform[12] = json_float(translation, 0, 0.0f);
                node.transform[13] = json_float(translation, 1, 0.0f);
                node.transform[14] = json_float(translation, 2, 0.0f);
                node.transform[15] = 1.0f;
            }

            if (source_node.contains("children") && source_node["children"].is_array())
            {
                for (const Json& child : source_node["children"])
                {
                    if (!child.is_number_integer()) continue;
                    const int child_index = child.get<int>();
                    if (child_index < 0 || static_cast<size_t>(child_index) >= model->nodes.size()) continue;
                    node.children.push_back(child_index);
                    has_parent[static_cast<size_t>(child_index)] = true;
                }
            }
        }

        if (document.contains("scenes") && document["scenes"].is_array() && !document["scenes"].empty())
        {
            const int scene_index = std::clamp(json_int(document, "scene", 0), 0,
                                                static_cast<int>(document["scenes"].size() - 1));
            const Json& scene = document["scenes"][static_cast<size_t>(scene_index)];
            if (scene.contains("nodes") && scene["nodes"].is_array())
            {
                for (const Json& root : scene["nodes"])
                {
                    if (root.is_number_integer())
                    {
                        const int index = root.get<int>();
                        if (index >= 0 && static_cast<size_t>(index) < model->nodes.size())
                            model->roots.push_back(index);
                    }
                }
            }
        }
        if (model->roots.empty())
        {
            for (size_t i = 0; i < has_parent.size(); ++i)
            {
                if (!has_parent[i]) model->roots.push_back(static_cast<int>(i));
            }
        }

        const bool has_geometry = std::any_of(model->meshes.begin(), model->meshes.end(),
            [](const ModelMesh& mesh) { return !mesh.primitives.empty(); });
        return has_geometry && !model->nodes.empty() && !model->roots.empty();
    }

    void destroy_runtime_model(RuntimeControllerModel& model)
    {
        if (!model.textures.empty())
        {
            glDeleteTextures(static_cast<GLsizei>(model.textures.size()), model.textures.data());
            model.textures.clear();
        }
        if (model.space != XR_NULL_HANDLE)
        {
            xrDestroySpace(model.space);
            model.space = XR_NULL_HANDLE;
        }
        if (model.handle != XR_NULL_HANDLE && g_destroy_render_model)
        {
            g_destroy_render_model(model.handle);
            model.handle = XR_NULL_HANDLE;
        }
    }

    void destroy_models(void)
    {
        for (RuntimeControllerModel& model : g_models) destroy_runtime_model(model);
        g_models.clear();
    }

    void log_render_model_error(const char* operation, XrResult result)
    {

        char result_text[XR_MAX_RESULT_STRING_SIZE] = {};
        if (g_instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(g_instance, result, result_text)))
        {

            app_log("openxr", "%s failed: %s (%d)", operation, result_text, static_cast<int>(result));
        }
        else
        {

            app_log("openxr", "%s failed with XrResult %d", operation, static_cast<int>(result));
        }
    }

    bool build_runtime_model(XrRenderModelIdEXT model_id)
    {
        RuntimeControllerModel model;
        XrRenderModelCreateInfoEXT create_info{XR_TYPE_RENDER_MODEL_CREATE_INFO_EXT};
        create_info.renderModelId = model_id;
        create_info.gltfExtensionCount = 0;
        create_info.gltfExtensions = nullptr;
        const XrResult create_result = g_create_render_model(g_session, &create_info, &model.handle);
        if (XR_FAILED(create_result))
        {
            log_render_model_error("xrCreateRenderModelEXT", create_result);
            return false;
        }

        XrInteractionRenderModelTopLevelUserPathGetInfoEXT path_info{
            XR_TYPE_INTERACTION_RENDER_MODEL_TOP_LEVEL_USER_PATH_GET_INFO_EXT};
        path_info.topLevelUserPathCount = static_cast<uint32_t>(g_hand_paths.size());
        path_info.topLevelUserPaths = g_hand_paths.data();
        XrPath pose_path = XR_NULL_PATH;
        const XrResult path_result = g_get_render_model_user_path(model.handle, &path_info, &pose_path);
        if (XR_FAILED(path_result))
        {
            log_render_model_error("xrGetRenderModelPoseTopLevelUserPathEXT", path_result);
            destroy_runtime_model(model);
            return false;
        }
        if (pose_path == g_hand_paths[0]) model.hand = 0;
        else if (pose_path == g_hand_paths[1]) model.hand = 1;
        else
        {
            destroy_runtime_model(model);
            return false;
        }

        XrRenderModelPropertiesGetInfoEXT model_properties_info{
            XR_TYPE_RENDER_MODEL_PROPERTIES_GET_INFO_EXT};
        XrRenderModelPropertiesEXT model_properties{XR_TYPE_RENDER_MODEL_PROPERTIES_EXT};
        const XrResult properties_result =
            g_get_render_model_properties(model.handle, &model_properties_info, &model_properties);
        if (XR_FAILED(properties_result))
        {
            log_render_model_error("xrGetRenderModelPropertiesEXT", properties_result);
            destroy_runtime_model(model);
            return false;
        }

        XrRenderModelAssetCreateInfoEXT asset_create_info{XR_TYPE_RENDER_MODEL_ASSET_CREATE_INFO_EXT};
        asset_create_info.cacheId = model_properties.cacheId;
        XrRenderModelAssetEXT asset = XR_NULL_HANDLE;
        const XrResult asset_result = g_create_render_model_asset(g_session, &asset_create_info, &asset);
        if (XR_FAILED(asset_result))
        {
            log_render_model_error("xrCreateRenderModelAssetEXT", asset_result);
            destroy_runtime_model(model);
            return false;
        }

        XrRenderModelAssetDataEXT data_info{XR_TYPE_RENDER_MODEL_ASSET_DATA_EXT};
        XrResult data_result = g_get_render_model_asset_data(asset, nullptr, &data_info);
        std::vector<uint8_t> glb;
        if ((data_result == XR_SUCCESS || data_result == XR_ERROR_SIZE_INSUFFICIENT) &&
            data_info.bufferCountOutput > 0)
        {
            glb.resize(data_info.bufferCountOutput);
            data_info.bufferCapacityInput = static_cast<uint32_t>(glb.size());
            data_info.buffer = glb.data();
            data_result = g_get_render_model_asset_data(asset, nullptr, &data_info);
        }

        XrRenderModelAssetPropertiesGetInfoEXT asset_properties_info{
            XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_GET_INFO_EXT};
        XrRenderModelAssetPropertiesEXT asset_properties{XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_EXT};
        std::vector<XrRenderModelAssetNodePropertiesEXT> animation_nodes(
            model_properties.animatableNodeCount);
        XrResult asset_properties_result = XR_SUCCESS;
        if (!animation_nodes.empty())
        {
            asset_properties.nodePropertyCount = static_cast<uint32_t>(animation_nodes.size());
            asset_properties.nodeProperties = animation_nodes.data();
            asset_properties_result = g_get_render_model_asset_properties(asset, &asset_properties_info,
                                                                           &asset_properties);
        }

        g_destroy_render_model_asset(asset);
        if (XR_FAILED(data_result) || XR_FAILED(asset_properties_result) || glb.empty() ||
            !parse_glb(glb, animation_nodes, &model))
        {
            if (XR_FAILED(data_result)) log_render_model_error("xrGetRenderModelAssetDataEXT", data_result);
            if (XR_FAILED(asset_properties_result)) log_render_model_error("xrGetRenderModelAssetPropertiesEXT", asset_properties_result);
            app_log("openxr", "Could not parse runtime controller model for %s hand (asset bytes=%zu)",
                    model.hand == 0 ? "left" : "right", glb.size());
            destroy_runtime_model(model);
            return false;
        }

        model.node_states.resize(model_properties.animatableNodeCount);
        for (XrRenderModelNodeStateEXT& node : model.node_states)
        {
            node.nodePose.orientation.w = 1.0f;
            node.isVisible = XR_TRUE;
        }
        XrRenderModelSpaceCreateInfoEXT space_info{XR_TYPE_RENDER_MODEL_SPACE_CREATE_INFO_EXT};
        space_info.renderModel = model.handle;
        const XrResult space_result = g_create_render_model_space(g_session, &space_info, &model.space);
        if (XR_FAILED(space_result))
        {
            log_render_model_error("xrCreateRenderModelSpaceEXT", space_result);
            destroy_runtime_model(model);
            return false;
        }

        app_log("openxr", "Loaded runtime controller model for %s hand (%zu meshes, %zu animatable nodes)",
                model.hand == 0 ? "left" : "right", model.meshes.size(), model.node_states.size());
        g_models.push_back(std::move(model));
        return true;
    }

    void enumerate_models(void)
    {
        destroy_models();
        XrInteractionRenderModelIdsEnumerateInfoEXT enumerate_info{
            XR_TYPE_INTERACTION_RENDER_MODEL_IDS_ENUMERATE_INFO_EXT};
        uint32_t count = 0;
        XrResult result = g_enumerate_interaction_render_model_ids(
            g_session, &enumerate_info, 0, &count, nullptr);
        if (XR_FAILED(result))
        {
            log_render_model_error("xrEnumerateInteractionRenderModelIdsEXT(count)", result);
            g_dirty = false;
            return;
        }
        app_log("openxr", "Runtime enumerated %u interaction render model(s)", count);
        if (count == 0)
        {
            g_dirty = false;
            if (!g_logged_empty)
            {
                app_log("openxr", "No runtime controller models were returned; verify the active interaction profile and action bindings");
                g_logged_empty = true;
            }
            return;
        }

        std::vector<XrRenderModelIdEXT> ids(count);
        result = g_enumerate_interaction_render_model_ids(
            g_session, &enumerate_info, count, &count, ids.data());
        if (XR_FAILED(result))
        {
            log_render_model_error("xrEnumerateInteractionRenderModelIdsEXT(data)", result);
            return;
        }

        for (XrRenderModelIdEXT id : ids) build_runtime_model(id);
        g_logged_empty = g_models.empty();
        if (g_models.empty())
        {
            app_log("openxr", "No runtime render models could be associated with the left or right controller");
        }
        g_dirty = false;
    }

    void quaternion_matrix(const float quaternion[4], GLfloat matrix[16])
    {
        const float x = quaternion[0];
        const float y = quaternion[1];
        const float z = quaternion[2];
        const float w = quaternion[3];
        const float xx = x * x;
        const float yy = y * y;
        const float zz = z * z;
        const float xy = x * y;
        const float xz = x * z;
        const float yz = y * z;
        const float wx = w * x;
        const float wy = w * y;
        const float wz = w * z;

        matrix[0] = 1.0f - 2.0f * (yy + zz);
        matrix[1] = 2.0f * (xy + wz);
        matrix[2] = 2.0f * (xz - wy);
        matrix[3] = 0.0f;
        matrix[4] = 2.0f * (xy - wz);
        matrix[5] = 1.0f - 2.0f * (xx + zz);
        matrix[6] = 2.0f * (yz + wx);
        matrix[7] = 0.0f;
        matrix[8] = 2.0f * (xz + wy);
        matrix[9] = 2.0f * (yz - wx);
        matrix[10] = 1.0f - 2.0f * (xx + yy);
        matrix[11] = 0.0f;
        matrix[12] = 0.0f;
        matrix[13] = 0.0f;
        matrix[14] = 0.0f;
        matrix[15] = 1.0f;
    }

    void draw_primitive(const ModelPrimitive& primitive)
    {
        if (primitive.alpha_blend)
        {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        else
        {
            glDisable(GL_BLEND);
        }

        if (primitive.alpha_test)
        {
            glEnable(GL_ALPHA_TEST);
            glAlphaFunc(GL_GREATER, primitive.alpha_cutoff);
        }
        else
        {
            glDisable(GL_ALPHA_TEST);
        }

        if (primitive.texture)
        {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, primitive.texture);
            if (primitive.opaque_alpha)
            {
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
                glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
                glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
                glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PRIMARY_COLOR);
                glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
                glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
                glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
                glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PRIMARY_COLOR);
                glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
            }
            else
            {
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            }
        }
        else
        {
            glDisable(GL_TEXTURE_2D);
        }

        glColor4fv(primitive.base_color);
        glBegin(GL_TRIANGLES);
        for (uint32_t index : primitive.indices)
        {
            const size_t vertex = static_cast<size_t>(index);
            if (vertex * 3 + 2 >= primitive.positions.size()) continue;
            if (primitive.texture && vertex * 2 + 1 < primitive.texcoords.size())
            {
                glTexCoord2f(primitive.texcoords[vertex * 2], primitive.texcoords[vertex * 2 + 1]);
            }
            glVertex3f(primitive.positions[vertex * 3], primitive.positions[vertex * 3 + 1],
                       primitive.positions[vertex * 3 + 2]);
        }
        glEnd();
    }

    void draw_node(const RuntimeControllerModel& model, int node_index, size_t depth)
    {
        if (node_index < 0 || static_cast<size_t>(node_index) >= model.nodes.size() ||
            depth > model.nodes.size())
        {
            return;
        }

        const ModelNode& node = model.nodes[static_cast<size_t>(node_index)];
        const XrRenderModelNodeStateEXT* state = nullptr;
        if (node.animation_index >= 0 &&
            static_cast<size_t>(node.animation_index) < model.node_states.size())
        {
            state = &model.node_states[static_cast<size_t>(node.animation_index)];
            if (!state->isVisible) return;
        }

        glPushMatrix();
        if (state)
        {
            const float q[4] = {state->nodePose.orientation.x, state->nodePose.orientation.y,
                                state->nodePose.orientation.z, state->nodePose.orientation.w};
            GLfloat rotation[16] = {};
            quaternion_matrix(q, rotation);
            glTranslatef(state->nodePose.position.x, state->nodePose.position.y,
                         state->nodePose.position.z);
            glMultMatrixf(rotation);
        }
        else
        {
            glMultMatrixf(node.transform);
        }

        if (node.mesh >= 0 && static_cast<size_t>(node.mesh) < model.meshes.size())
        {
            for (const ModelPrimitive& primitive : model.meshes[static_cast<size_t>(node.mesh)].primitives)
            {
                draw_primitive(primitive);
            }
        }
        for (int child : node.children) draw_node(model, child, depth + 1);
        glPopMatrix();
    }
}

bool vr_controller_models_initialize(XrInstance instance, XrSession session,
                                     XrSpace, const XrPath hand_paths[2])
{
    g_instance = instance;
    g_session = session;
    g_hand_paths = {hand_paths[0], hand_paths[1]};
    g_manual_hand = -1;
    g_dirty = true;
    g_logged_empty = false;
    g_enabled = instance != XR_NULL_HANDLE && session != XR_NULL_HANDLE &&
                load_extension_functions(instance);
    if (!g_enabled)
    {
        app_log("openxr", "Runtime controller render-model extensions are unavailable; controller pointer rays remain enabled");
        return false;
    }

    app_log("openxr", "Runtime controller render-model extensions enabled");
    return true;
}

void vr_controller_models_shutdown(void)
{
    destroy_models();
    g_instance = XR_NULL_HANDLE;
    g_session = XR_NULL_HANDLE;
    g_hand_paths = {XR_NULL_PATH, XR_NULL_PATH};
    g_manual_hand = -1;
    g_enabled = false;
    g_dirty = false;
    g_logged_empty = false;
    g_create_render_model = nullptr;
    g_destroy_render_model = nullptr;
    g_get_render_model_properties = nullptr;
    g_create_render_model_space = nullptr;
    g_create_render_model_asset = nullptr;
    g_destroy_render_model_asset = nullptr;
    g_get_render_model_asset_data = nullptr;
    g_get_render_model_asset_properties = nullptr;
    g_get_render_model_state = nullptr;
    g_enumerate_interaction_render_model_ids = nullptr;
    g_get_render_model_user_path = nullptr;
}

void vr_controller_models_mark_dirty(void)
{
    if (g_enabled) g_dirty = true;
}

void vr_controller_models_set_manual_hand(int hand)
{
    g_manual_hand = hand >= 0 && hand < 2 ? hand : -1;
}

void vr_controller_models_update(XrSpace base_space, XrTime display_time, bool actions_synced)
{
    if (!g_enabled || !actions_synced || base_space == XR_NULL_HANDLE) return;
    if (g_dirty) enumerate_models();

    for (RuntimeControllerModel& model : g_models)
    {
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        const XrResult locate_result = xrLocateSpace(model.space, base_space, display_time, &location);
        model.tracked = XR_SUCCEEDED(locate_result) &&
            (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0 &&
            (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
        if (model.tracked) model.pose = location.pose;

        if (!model.node_states.empty())
        {
            XrRenderModelStateGetInfoEXT state_info{XR_TYPE_RENDER_MODEL_STATE_GET_INFO_EXT};
            state_info.displayTime = display_time;
            XrRenderModelStateEXT state{XR_TYPE_RENDER_MODEL_STATE_EXT};
            state.nodeStateCount = static_cast<uint32_t>(model.node_states.size());
            state.nodeStates = model.node_states.data();
            if (XR_FAILED(g_get_render_model_state(model.handle, &state_info, &state)))
            {
                for (XrRenderModelNodeStateEXT& node : model.node_states) node.isVisible = XR_TRUE;
            }
        }
    }
}

void vr_controller_models_render(const XrView& view, int width, int height, bool depth_test,
                                  bool left_hand_connected, bool right_hand_connected)
{
    if (!g_enabled || g_models.empty() || width <= 0 || height <= 0) return;

    GLint previous_matrix_mode = GL_MODELVIEW;
    GLint previous_viewport[4] = {};
    glGetIntegerv(GL_MATRIX_MODE, &previous_matrix_mode);
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glPushAttrib(GL_ALL_ATTRIB_BITS);

    glDisable(GL_TEXTURE_2D);
    glDisable(GL_LIGHTING);
    if (depth_test)
    {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_TRUE);
    }
    else
    {
        glDisable(GL_DEPTH_TEST);
    }
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, width, height);

    const float near_clip = 0.03f;
    const float far_clip = 50.0f;
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glFrustum(near_clip * std::tan(view.fov.angleLeft),
              near_clip * std::tan(view.fov.angleRight),
              near_clip * std::tan(view.fov.angleDown),
              near_clip * std::tan(view.fov.angleUp), near_clip, far_clip);

    const float inverse_view_orientation[4] = {
        -view.pose.orientation.x, -view.pose.orientation.y,
        -view.pose.orientation.z, view.pose.orientation.w
    };
    GLfloat view_rotation[16] = {};
    quaternion_matrix(inverse_view_orientation, view_rotation);

    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();
    glMultMatrixf(view_rotation);
    glTranslatef(-view.pose.position.x, -view.pose.position.y, -view.pose.position.z);

    for (const RuntimeControllerModel& model : g_models)
    {
        const bool hand_connected = model.hand == 0 ? left_hand_connected :
                                     model.hand == 1 ? right_hand_connected : false;
        if (!model.tracked || !hand_connected || model.hand == g_manual_hand) continue;

        const float orientation[4] = {model.pose.orientation.x, model.pose.orientation.y,
                                      model.pose.orientation.z, model.pose.orientation.w};
        GLfloat model_rotation[16] = {};
        quaternion_matrix(orientation, model_rotation);
        glPushMatrix();
        glTranslatef(model.pose.position.x, model.pose.position.y, model.pose.position.z);
        glMultMatrixf(model_rotation);
        for (int root : model.roots) draw_node(model, root, 0);
        glPopMatrix();
    }

    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(static_cast<GLenum>(previous_matrix_mode));
    glPopAttrib();
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2], previous_viewport[3]);
}

bool vr_controller_models_enabled(void)
{
    return g_enabled && !g_models.empty();
}

#endif
