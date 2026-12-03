#include "core/image_io.h"
#include "core/compression.h"

#include <algorithm>
#include <cmath>
#include <climits>
#include <fstream>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
// Pristine stb_image (the SDL copy is patched to need SDL typedefs); static so it cannot clash with other copies.
#include "../../thirdparty/SFML/extlibs/headers/stb_image/stb_image.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace gfx {
std::vector<uint8_t> InflateZlibData(const uint8_t* data,size_t bytes,size_t expectedBytes){
    if(!expectedBytes||expectedBytes>32u*1024*1024||bytes>size_t(INT_MAX))throw std::runtime_error("Compressed data exceeds its native decoding bound");
    std::vector<uint8_t> result(expectedBytes);
    if(stbi_zlib_decode_buffer(reinterpret_cast<char*>(result.data()),int(result.size()),reinterpret_cast<const char*>(data),int(bytes))!=int(expectedBytes))throw std::runtime_error("Invalid compressed data length");
    return result;
}
namespace {
using Json = nlohmann::json;
} // namespace
Image LoadImage(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read image " + file.u8string());
    const std::vector<char> bytes{std::istreambuf_iterator<char>(input), {}};
    int w = 0, h = 0, n = 0;
    auto* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &w, &h, &n, 4);
    if (!pixels) throw std::runtime_error("Unsupported or corrupt BMP/PNG image " + file.u8string() + ": " + stbi_failure_reason());
    Image image; image.width = static_cast<uint32_t>(w); image.height = static_cast<uint32_t>(h);
    image.rgba.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
    stbi_image_free(pixels);
    return image;
}
void WritePng(const std::filesystem::path& file, const Image& image) {
    if (!image.width || !image.height || image.rgba.size() != static_cast<size_t>(image.width) * image.height * 4) throw std::runtime_error("Invalid image for PNG output");
    int length = 0;
    auto* data = stbi_write_png_to_mem(image.rgba.data(), static_cast<int>(image.width) * 4, static_cast<int>(image.width), static_cast<int>(image.height), 4, &length);
    if (!data) throw std::runtime_error("PNG encoding failed");
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(data), length);
    STBIW_FREE(data);
    if (!output) throw std::runtime_error("Cannot write PNG " + file.u8string());
}
void WriteBmp(const std::filesystem::path& file,const Image& image){
    const uint64_t bytes=uint64_t(image.width)*image.height*4;
    if(!image.width||!image.height||bytes!=image.rgba.size()||bytes>UINT32_MAX-54||image.width>INT32_MAX||image.height>INT32_MAX)throw std::runtime_error("Invalid image for BMP output");
    std::vector<uint8_t> out(54+static_cast<size_t>(bytes));
    auto u32=[&](size_t offset,uint32_t value){for(unsigned i=0;i<4;++i)out[offset+i]=static_cast<uint8_t>(value>>(i*8));};
    out[0]='B';out[1]='M';u32(2,static_cast<uint32_t>(out.size()));u32(10,54);u32(14,40);u32(18,image.width);u32(22,image.height);out[26]=1;out[28]=32;u32(34,static_cast<uint32_t>(bytes));
    for(uint32_t y=0;y<image.height;++y)for(uint32_t x=0;x<image.width;++x){const auto source=(size_t(y)*image.width+x)*4,destination=54+(size_t(image.height-1-y)*image.width+x)*4;
        out[destination]=image.rgba[source+2];out[destination+1]=image.rgba[source+1];out[destination+2]=image.rgba[source];out[destination+3]=image.rgba[source+3];}
    std::ofstream stream(file,std::ios::binary|std::ios::trunc);stream.write(reinterpret_cast<const char*>(out.data()),static_cast<std::streamsize>(out.size()));
    if(!stream)throw std::runtime_error("Cannot write BMP "+file.u8string());
}
Image ComposeDrawOutline(const Image& original,const Image& coverageA,const Image& coverageB,uint32_t thickness,ImageSourceEncoding sourceEncoding){
    const auto pixels=size_t(original.width)*original.height;
    if(!pixels||original.rgba.size()!=pixels*4||thickness<1||thickness>8)throw std::runtime_error("Invalid outline image or thickness");
    for(const auto* image:{&coverageA,&coverageB}){
        if(image->width!=original.width||image->height!=original.height)throw ImageExtentMismatch(original.width,original.height,image->width,image->height);
        if(image->rgba.size()!=pixels*4)throw std::runtime_error("Invalid outline coverage image");
    }
    std::vector<uint8_t> mask(pixels);
    for(size_t p=0;p<pixels;++p)mask[p]=coverageA.rgba[p*4]!=coverageB.rgba[p*4]||coverageA.rgba[p*4+1]!=coverageB.rgba[p*4+1]||coverageA.rgba[p*4+2]!=coverageB.rgba[p*4+2];
    auto result=original;
    // Palette is authored in display-sRGB bytes. Store it in the same encoding
    // as the original image so the viewer's display transform keeps its color.
    uint8_t orange[3]{255,140,0};
    if(sourceEncoding==ImageSourceEncoding::Linear)
        for(auto& channel:orange)channel=static_cast<uint8_t>(std::lround(SrgbToLinear(channel/255.0f)*255.0f));
    auto covered=[&](int64_t x,int64_t y){return x>=0&&y>=0&&x<original.width&&y<original.height&&mask[size_t(y)*original.width+size_t(x)];};
    for(uint32_t y=0;y<original.height;++y)for(uint32_t x=0;x<original.width;++x)if(mask[size_t(y)*original.width+x]){
        bool boundary=false;
        for(int distance=1;distance<=static_cast<int>(thickness)&&!boundary;++distance)boundary=!covered(int64_t(x)-distance,y)||!covered(int64_t(x)+distance,y)||!covered(x,int64_t(y)-distance)||!covered(x,int64_t(y)+distance);
        if(boundary){const auto p=(size_t(y)*original.width+x)*4;result.rgba[p]=orange[0];result.rgba[p+1]=orange[1];result.rgba[p+2]=orange[2];result.rgba[p+3]=255;}
    }
    return result;
}
Image MakeDrawOverlay(const Image& coverageA,const Image& coverageB,const Image& colors,ImageSourceEncoding encoding,bool outline,uint8_t opacity){
    Image result;result.width=colors.width;result.height=colors.height;result.rgba.resize(colors.rgba.size());
    if(outline)return ComposeDrawOutline(result,coverageA,coverageB,2);
    if(colors.rgba.size()!=size_t(colors.width)*colors.height*4||!colors.width||!colors.height)throw std::runtime_error("Invalid diagnostic image");
    for(const auto* image:{&coverageA,&coverageB}){
        if(image->width!=colors.width||image->height!=colors.height)throw ImageExtentMismatch(colors.width,colors.height,image->width,image->height);
        if(image->rgba.size()!=colors.rgba.size())throw std::runtime_error("Invalid diagnostic coverage");
    }
    const ImageDisplayRange range;
    for(size_t p=0;p<colors.rgba.size();p+=4){
        const bool covered=coverageA.rgba[p]!=coverageB.rgba[p]||coverageA.rgba[p+1]!=coverageB.rgba[p+1]||coverageA.rgba[p+2]!=coverageB.rgba[p+2];
        if(covered){for(int c=0;c<3;++c)result.rgba[p+c]=range.MapColor(colors.rgba[p+c],encoding,true);result.rgba[p+3]=opacity;}
    }
    return result;
}
Image ConvertToPng(const std::filesystem::path& source, const std::filesystem::path& png) {
    auto image = LoadImage(source);
    WritePng(png, image);
    return image;
}
Json CompareImages(const Image& a, const Image& b, const std::filesystem::path& diffPng) {
    if (a.width != b.width || a.height != b.height) throw ImageExtentMismatch(a.width, a.height, b.width, b.height);
    const size_t pixels = static_cast<size_t>(a.width) * a.height;
    uint64_t sum[4]{}, sumSquaredRgb = 0, differing = 0; uint8_t peak[4]{};
    for (size_t p = 0; p < pixels; ++p) {
        bool pixelDiffers = false;
        for (int c = 0; c < 4; ++c) {
            const int d = std::abs(int(a.rgba[p * 4 + c]) - int(b.rgba[p * 4 + c]));
            sum[c] += d; peak[c] = std::max<uint8_t>(peak[c], static_cast<uint8_t>(d));
            if (c < 3) sumSquaredRgb += static_cast<uint64_t>(d) * d;
            pixelDiffers |= d != 0;
        }
        differing += pixelDiffers;
    }
    const char* names[4]{"r", "g", "b", "a"};
    Json maxDiff = Json::object(), meanDiff = Json::object();
    int overall = 0;
    for (int c = 0; c < 4; ++c) { maxDiff[names[c]] = peak[c]; meanDiff[names[c]] = pixels ? double(sum[c]) / pixels : 0.0; overall = std::max<int>(overall, peak[c]); }
    const double mse = pixels ? double(sumSquaredRgb) / (double(pixels) * 3.0) : 0.0;
    Json result{{"extent_equal", true}, {"width", a.width}, {"height", a.height}, {"pixels", pixels},
        {"max_abs_diff", maxDiff}, {"mean_abs_diff", meanDiff}, {"max_abs_diff_overall", overall},
        {"differing_pixels", differing}, {"differing_fraction", pixels ? double(differing) / pixels : 0.0},
        {"identical", differing == 0}, {"psnr_db", mse > 0.0 ? Json(10.0 * std::log10(255.0 * 255.0 / mse)) : Json(nullptr)},
        {"psnr_note", "PSNR over RGB; null means identical (infinite)"}};
    if (!diffPng.empty()) {
        Image diff; diff.width = a.width; diff.height = a.height; diff.rgba.resize(a.rgba.size());
        const double scale = overall > 0 ? 255.0 / overall : 1.0;
        for (size_t p = 0; p < pixels; ++p) {
            for (int c = 0; c < 3; ++c)
                diff.rgba[p * 4 + c] = static_cast<uint8_t>(std::min(255.0, std::abs(int(a.rgba[p * 4 + c]) - int(b.rgba[p * 4 + c])) * scale + 0.5));
            diff.rgba[p * 4 + 3] = 255;
        }
        WritePng(diffPng, diff);
        result["diff_image"] = diffPng.u8string(); result["diff_scale"] = scale;
    }
    return result;
}
Json CompareImages(const std::filesystem::path& a, const std::filesystem::path& b, const std::filesystem::path& diffPng) {
    auto result = CompareImages(LoadImage(a), LoadImage(b), diffPng);
    result["a"] = a.u8string(); result["b"] = b.u8string();
    return result;
}
} // namespace gfx
