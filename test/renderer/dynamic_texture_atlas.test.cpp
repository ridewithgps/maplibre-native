#include <mln/test/util.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/command_encoder.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/dynamic_texture_atlas.hpp>
#include <mln/gfx/headless_backend.hpp>
#include <mln/gfx/upload_pass.hpp>
#include <mln/renderer/image_manager.hpp>
#include <mln/style/image_impl.hpp>
#include <mln/tile/geometry_tile.hpp>

#include <deque>

using namespace mln;

namespace {

Immutable<style::Image::Impl> makeImage(const std::string& id, bool sdf, Size size = {16, 16}) {
    return makeMutable<style::Image::Impl>(id, PremultipliedImage(size), 1.0f, sdf);
}

Immutable<style::Image::Impl> makeIcon(const std::string& id, uint8_t fill, Size size = {16, 16}) {
    PremultipliedImage image(size);
    image.fill(fill);
    return makeMutable<style::Image::Impl>(id, std::move(image), 1.0f);
}

class ImageMapRequestor : public ImageRequestor {
public:
    explicit ImageMapRequestor(std::shared_ptr<ImageManager> imageManager_)
        : ImageRequestor(std::move(imageManager_)) {}

    void onImagesAvailable(ImageMap icons_, ImageMap patterns_, ImageVersionMap versionMap_, uint64_t) override {
        icons = std::move(icons_);
        patterns = std::move(patterns_);
        versionMap = std::move(versionMap_);
    }

    ImageMap icons;
    ImageMap patterns;
    ImageVersionMap versionMap;
};

class DynamicTextureAtlasTest : public ::testing::Test {
protected:
    std::unique_ptr<gfx::HeadlessBackend> backend = gfx::HeadlessBackend::Create({64, 64});
    gfx::BackendScope scope{*backend->getRendererBackend()};
    gfx::Context& context = backend->getRendererBackend()->getContext();
    gfx::DynamicTextureAtlas dynTexAtlas{context};
    std::deque<gfx::ImageAtlas> atlases;

    const gfx::ImageAtlas& uploadPattern(const Immutable<style::Image::Impl>& image, int32_t version = 0) {
        atlases.push_back(dynTexAtlas.uploadIconsAndPatterns({}, {{image->id, image}}, {{image->id, version}}));
        return atlases.back();
    }

    // Lays out a tile that uses `imageId` as GeometryTileWorker does; `atlases` keeps it alive like a rendered tile.
    void layOut(const std::shared_ptr<ImageManager>& imageManager,
                const std::string& imageId,
                ImageType type = ImageType::Icon) {
        ImageMapRequestor requestor(imageManager);
        imageManager->getImages(requestor, {ImageDependencies{{imageId, type}}, 0});
        atlases.push_back(
            dynTexAtlas.uploadIconsAndPatterns(requestor.icons, requestor.patterns, requestor.versionMap));
    }

    // Runs one frame of every tile still alive, as GeometryTileRenderData::prepare does.
    void renderFrame(const ImageManager& imageManager) {
        for (auto& atlas : atlases) {
            updateImages(atlas, imageManager, true);
            updateImages(atlas, imageManager, false);
        }
    }

    // The number of image uploads into the atlas texture so far. Deferred uploads (GL, Vulkan, WebGPU) are
    // flushed first so every backend counts the same uploads.
    int uploads() {
        auto encoder = context.createCommandEncoder();
        {
            auto uploadPass = encoder->createUploadPass("test", backend->getRendererBackend()->getDefaultRenderable());
            for (auto& atlas : atlases) {
                atlas.dynamicTexture->uploadDeferredImages(*uploadPass);
            }
        }
        return context.threadSafeCopyRenderingStats().numTextureUpdates;
    }

    void TearDown() override {
        for (const auto& imageAtlas : atlases) {
            dynTexAtlas.removeTextures(imageAtlas.textureHandles, imageAtlas.dynamicTexture);
        }
    }
};

} // namespace

TEST_F(DynamicTextureAtlasTest, SharesAllocationWithinImageRevision) {
    const auto image = makeImage("pattern", false);

    const auto firstAtlas = uploadPattern(image);
    EXPECT_EQ(firstAtlas.dynamicTexture->getVersion(firstAtlas.textureHandles.at(0).getId()), 0);

    const auto secondAtlas = uploadPattern(image, 1);

    EXPECT_EQ(firstAtlas.textureHandles.at(0).getId(), secondAtlas.textureHandles.at(0).getId());
    EXPECT_EQ(firstAtlas.textureHandles.at(0).getRectangle(), secondAtlas.textureHandles.at(0).getRectangle());

    EXPECT_EQ(secondAtlas.dynamicTexture->getVersion(secondAtlas.textureHandles.at(0).getId()), 1);
}

TEST_F(DynamicTextureAtlasTest, ReplacedSameImageGetsSameAllocation) {
    const auto original = uploadPattern(makeImage("pattern", false), 0).textureHandles.at(0);
    const auto sdf = uploadPattern(makeImage("pattern", true), 1).textureHandles.at(0);
    const auto toggledBack = uploadPattern(makeImage("pattern", false), 2).textureHandles.at(0);

    EXPECT_EQ(original.getRectangle(), sdf.getRectangle());
    EXPECT_EQ(original.getRectangle(), toggledBack.getRectangle());
    EXPECT_EQ(sdf.getRectangle(), toggledBack.getRectangle());
}

TEST_F(DynamicTextureAtlasTest, IconAndPatternUsageDoNotShareAllocation) {
    const auto icon = makeImage("icon", false);
    const auto pattern = makeImage("pattern", false);

    atlases.push_back(dynTexAtlas.uploadIconsAndPatterns({{icon->id, icon}}, {{pattern->id, pattern}}, {}));
    const auto& imageAtlas = atlases.back();

    ASSERT_EQ(2u, imageAtlas.textureHandles.size());
    EXPECT_NE(imageAtlas.textureHandles[0].getRectangle(), imageAtlas.textureHandles[1].getRectangle());
}

TEST_F(DynamicTextureAtlasTest, ReleasedRevisionGetsSameAllocation) {
    const auto image = makeImage("pattern", false);
    const auto imageAtlas = dynTexAtlas.uploadIconsAndPatterns({}, {{image->id, image}}, {});
    const auto releasedId = imageAtlas.textureHandles.at(0).getId();
    dynTexAtlas.removeTextures(imageAtlas.textureHandles, imageAtlas.dynamicTexture);

    EXPECT_EQ(releasedId, uploadPattern(image).textureHandles.at(0).getId());
}

// A style swap (setStyleURL) replaces the image list, so the renderer removes each sprite image and adds the new
// style's image of the same name. Tiles still on screen hold the old image's atlas bin while the new style lays out.
TEST_F(DynamicTextureAtlasTest, ReaddedImageIsUploadedIntoBinStillHeldByAnotherTile) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOut(imageManager, "badge");
    const auto onScreenBin = atlases.back().textureHandles.at(0).getId();
    renderFrame(*imageManager);
    const auto uploadsOfOldImage = uploads();

    imageManager->removeImage("badge");
    imageManager->addImage(makeIcon("badge", 0x22));
    layOut(imageManager, "badge");
    renderFrame(*imageManager);

    ASSERT_EQ(onScreenBin, atlases.back().textureHandles.at(0).getId());
    EXPECT_EQ(uploadsOfOldImage + 1, uploads());
}

// Every swap bumps the image's version; the bin must catch up with one upload, not one per swap.
TEST_F(DynamicTextureAtlasTest, ImageReaddedSeveralTimesIsUploadedOnceIntoBinStillHeldByAnotherTile) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOut(imageManager, "badge");
    renderFrame(*imageManager);
    const auto uploadsOfOldImage = uploads();

    for (uint8_t fill : {0x22, 0x33, 0x44}) {
        imageManager->removeImage("badge");
        imageManager->addImage(makeIcon("badge", fill));
    }
    layOut(imageManager, "badge");
    for (int frame = 0; frame < 4; ++frame) {
        renderFrame(*imageManager);
    }

    EXPECT_EQ(uploadsOfOldImage + 1, uploads());
}

TEST_F(DynamicTextureAtlasTest, ImageReaddedSeveralTimesIsUploadedOnceIntoNewBin) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    for (uint8_t fill : {0x22, 0x33, 0x44}) {
        imageManager->removeImage("badge");
        imageManager->addImage(makeIcon("badge", fill));
    }

    layOut(imageManager, "badge");
    for (int frame = 0; frame < 4; ++frame) {
        renderFrame(*imageManager);
    }

    EXPECT_EQ(1, uploads());
}

// The same-size update path patches held bins in place, but only when the image version beats the bin's.
TEST_F(DynamicTextureAtlasTest, UpdatedImageIsUploadedAfterItWasReadded) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOut(imageManager, "badge");
    imageManager->updateImage(makeIcon("badge", 0x22));
    renderFrame(*imageManager);
    imageManager->removeImage("badge");
    imageManager->addImage(makeIcon("badge", 0x33));
    renderFrame(*imageManager);
    const auto uploadsBeforeUpdate = uploads();

    imageManager->updateImage(makeIcon("badge", 0x44));
    renderFrame(*imageManager);

    EXPECT_EQ(uploadsBeforeUpdate + 1, uploads());
}

// A size change moves the image to a new bin; changing back must not reuse the old bin's stale pixels.
TEST_F(DynamicTextureAtlasTest, ImageResizedAndBackIsUploadedIntoBinStillHeldByAnotherTile) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOut(imageManager, "badge");
    const auto onScreenBin = atlases.back().textureHandles.at(0).getId();
    renderFrame(*imageManager);
    const auto uploadsOfOldImage = uploads();

    imageManager->updateImage(makeIcon("badge", 0x22, {20, 20}));
    imageManager->updateImage(makeIcon("badge", 0x33));
    layOut(imageManager, "badge");
    renderFrame(*imageManager);

    ASSERT_EQ(onScreenBin, atlases.back().textureHandles.at(0).getId());
    EXPECT_EQ(uploadsOfOldImage + 1, uploads());
}

// Guard, not a reproduction: this passes without the size check in updateImages. It keeps a monotonic version from
// copying a resized image into the smaller bin a tile laid out before the resize still holds.
TEST_F(DynamicTextureAtlasTest, ResizedImageIsNotPatchedIntoBinOfOldSize) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOut(imageManager, "badge");
    renderFrame(*imageManager);
    const auto uploadsOfOldImage = uploads();

    imageManager->updateImage(makeIcon("badge", 0x22, {20, 20}));
    renderFrame(*imageManager);

    EXPECT_EQ(uploadsOfOldImage, uploads());
}

// Fill patterns take the same route as icons, through ImageManager and the per-frame updateImages(..., false).
TEST_F(DynamicTextureAtlasTest, PatternIsPatchedAndReaddedPatternIsUploadedOnceIntoHeldBin) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("hatch", 0x11));
    layOut(imageManager, "hatch", ImageType::Pattern);
    const auto onScreenBin = atlases.back().textureHandles.at(0).getId();
    ASSERT_EQ(1u, atlases.back().patternPositions.size());
    renderFrame(*imageManager);
    const auto uploadsOfFirstImage = uploads();

    imageManager->updateImage(makeIcon("hatch", 0x22));
    renderFrame(*imageManager);
    EXPECT_EQ(uploadsOfFirstImage + 1, uploads());

    for (uint8_t fill : {0x33, 0x44}) {
        imageManager->removeImage("hatch");
        imageManager->addImage(makeIcon("hatch", fill));
    }
    layOut(imageManager, "hatch", ImageType::Pattern);
    renderFrame(*imageManager);
    renderFrame(*imageManager);

    ASSERT_EQ(onScreenBin, atlases.back().textureHandles.at(0).getId());
    EXPECT_EQ(uploadsOfFirstImage + 2, uploads());
}

// Bins are keyed by image id and size; 20x10 and 10x20 have the same area but cannot share a bin.
TEST_F(DynamicTextureAtlasTest, TransposedImageSizesDoNotShareAllocation) {
    const auto wide = makeIcon("badge", 0x11, {20, 10});
    const auto tall = makeIcon("badge", 0x22, {10, 20});

    atlases.push_back(dynTexAtlas.uploadIconsAndPatterns({{wide->id, wide}}, {}, {}));
    const auto wideRect = atlases.back().textureHandles.at(0).getRectangle();
    atlases.push_back(dynTexAtlas.uploadIconsAndPatterns({{tall->id, tall}}, {}, {}));
    const auto tallRect = atlases.back().textureHandles.at(0).getRectangle();

    EXPECT_NE(wideRect, tallRect);
    EXPECT_GT(wideRect.w, wideRect.h);
    EXPECT_GT(tallRect.h, tallRect.w);
}
