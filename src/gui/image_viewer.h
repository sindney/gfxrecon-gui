#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include <array>
#include <functional>
#include <imgui.h>
#include "analysis/image_orientation.h"
#include "analysis/image_display.h"

namespace gfx {
struct Image;
class ImageViewer {
public:
    void SetLiveImage(Image image);
    // Draws the live frame fitted into `available`. `outMin`/`outSize` receive the drawn image
    // rectangle, so a caller can map the mouse back to a source pixel.
    void DrawLivePreview(ImVec2 available, ImVec2* outMin = nullptr, ImVec2* outSize = nullptr) const;
    void LoadBmp(const std::filesystem::path& path,const std::string& aspect = {},const std::string& format = {});
    void LoadPng(const std::filesystem::path& path,const std::string& format = {},
                 const std::string& aspect = {}, const std::string& readbackFormat = {});
    // Draw selectors and image transforms share the first row; color controls
    // occupy the second row. Empty views display only their placeholder.
    void Draw(const std::string& details = {}, const std::string& tooltip = {},
              const std::function<void()>& beforeChannels = {});
    void Release();
    void SetOverlay(const std::filesystem::path& path);
    void ClearOverlay();
    bool HasOverlay()const{return overlayTexture_!=0;}
    void AbsoluteDifference(const ImageViewer& baseline, const ImageViewer& modified);
    void MakeThumbnail(const ImageViewer& image);
    bool DrawThumbnail(const char* id, float height = 68) const;
    void LoadThumbnailBmp(const std::filesystem::path& path,const std::string& aspect = {},const std::string& format = {});
    void LoadThumbnailPng(const std::filesystem::path& path, const std::string& aspect, const std::string& format);
    bool DrawPreview(const char* id, ImVec2 size, bool selected) const;
    // Same widget as DrawPreview, but the box keeps its full size when no image has arrived, so a
    // list of rows does not jump as thumbnails load.
    bool DrawPreviewSlot(const char* id, ImVec2 size, bool selected) const;
    unsigned TextureId() const { return texture_; }
    std::array<unsigned char, 4> Pixel(int x, int y) const;
    int Width() const { return width_; }
    int Height() const { return height_; }
    float Zoom() const { return zoom_; }
    bool SrgbDisplay() const { return srgbDisplay_; }
    ImageSourceEncoding SourceEncoding() const { return sourceEncoding_; }
    const ImageOrientation& Orientation()const{return orientation_;}
    const ImageDisplayRange& Range()const{return range_;}
    std::array<unsigned char,4> DisplayPixel(int x,int y)const;
    bool HasDepthValues()const{return !depthValues_.empty();}
private:
    void LoadDepthSamples(const std::filesystem::path& path, const std::string& aspect, const std::string& format);
    void Upload();
    unsigned texture_ = 0;
    unsigned overlayTexture_ = 0;
    int width_ = 0, height_ = 0;
    float zoom_ = 0.5f;
    bool fitToView_ = true;
    bool srgbDisplay_ = true;
    ImageSourceEncoding sourceEncoding_ = ImageSourceEncoding::Srgb;
    std::string sourceFormat_;
    bool channels_[4] = {true, true, true, true};
    std::vector<unsigned char> rgba_;
    std::string name_;
    ImageOrientation orientation_;
    ImageDisplayRange range_;
    bool scalar_=false;
    int rangeHandle_=0;
    float rangeDomainMaximum_=1;
    std::vector<float> depthValues_;
};
} // namespace gfx
