#include <mln/test/util.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/dynamic_texture_atlas.hpp>
#include <mln/gfx/headless_backend.hpp>
#include <mln/renderer/image_manager.hpp>
#include <mln/style/image_impl.hpp>

#include <deque>

using namespace mln;

namespace mln {
// Defined in geometry_tile.cpp; a rendered tile calls it every frame to patch updated images into its atlas.
void updateImages(gfx::ImageAtlas& imageAtlas, const ImageManager& imageManager, bool icons);
} // namespace mln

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

    void onImagesAvailable(ImageMap icons_, ImageMap, ImageVersionMap versionMap_, uint64_t) override {
        icons = std::move(icons_);
        versionMap = std::move(versionMap_);
    }

    ImageMap icons;
    ImageVersionMap versionMap;
};

class DynamicTextureAtlasTest : public ::testing::Test {
protected:
    std::unique_ptr<gfx::HeadlessBackend> backend = gfx::HeadlessBackend::Create({64, 64});
    gfx::BackendScope scope{*backend->getRendererBackend()};
    gfx::DynamicTextureAtlas dynTexAtlas{backend->getRendererBackend()->getContext()};
    std::deque<gfx::ImageAtlas> atlases;

    const gfx::ImageAtlas& uploadPattern(const Immutable<style::Image::Impl>& image, int32_t version = 0) {
        atlases.push_back(dynTexAtlas.uploadIconsAndPatterns({}, {{image->id, image}}, {{image->id, version}}));
        return atlases.back();
    }

    // Lays out a tile that uses `iconId` as GeometryTileWorker does; `atlases` keeps it alive like a rendered tile.
    void layOutIcon(const std::shared_ptr<ImageManager>& imageManager, const std::string& iconId) {
        ImageMapRequestor requestor(imageManager);
        imageManager->getImages(requestor, {ImageDependencies{{iconId, ImageType::Icon}}, 0});
        atlases.push_back(dynTexAtlas.uploadIconsAndPatterns(requestor.icons, {}, requestor.versionMap));
    }

    // The number of times the bin holding `atlas`'s only icon has been uploaded, after the tile's next frame.
    int32_t uploadsAfterNextFrame(gfx::ImageAtlas& atlas, const ImageManager& imageManager) {
        updateImages(atlas, imageManager, true);
        return atlas.dynamicTexture->getVersion(atlas.textureHandles.at(0).getId());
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
    layOutIcon(imageManager, "badge");
    auto& onScreen = atlases.back();
    const auto uploadsOfOldImage = uploadsAfterNextFrame(onScreen, *imageManager);

    imageManager->removeImage("badge");
    imageManager->addImage(makeIcon("badge", 0x22));
    layOutIcon(imageManager, "badge");
    auto& relaidOut = atlases.back();

    ASSERT_EQ(onScreen.textureHandles.at(0).getId(), relaidOut.textureHandles.at(0).getId());
    EXPECT_GT(uploadsAfterNextFrame(relaidOut, *imageManager), uploadsOfOldImage);
}

// The same-size update path patches held bins in place, but only when the image version beats the bin's.
TEST_F(DynamicTextureAtlasTest, UpdatedImageIsUploadedAfterItWasReadded) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOutIcon(imageManager, "badge");
    auto& onScreen = atlases.back();
    imageManager->updateImage(makeIcon("badge", 0x22));
    uploadsAfterNextFrame(onScreen, *imageManager);
    imageManager->removeImage("badge");
    imageManager->addImage(makeIcon("badge", 0x33));
    const auto uploadsBeforeUpdate = uploadsAfterNextFrame(onScreen, *imageManager);

    imageManager->updateImage(makeIcon("badge", 0x44));

    EXPECT_GT(uploadsAfterNextFrame(onScreen, *imageManager), uploadsBeforeUpdate);
}

// A size change moves the image to a new bin; changing back must not reuse the old bin's stale pixels.
TEST_F(DynamicTextureAtlasTest, ImageResizedAndBackIsUploadedIntoBinStillHeldByAnotherTile) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOutIcon(imageManager, "badge");
    auto& onScreen = atlases.back();
    const auto uploadsOfOldImage = uploadsAfterNextFrame(onScreen, *imageManager);

    imageManager->updateImage(makeIcon("badge", 0x22, {20, 20}));
    imageManager->updateImage(makeIcon("badge", 0x33));
    layOutIcon(imageManager, "badge");
    auto& relaidOut = atlases.back();

    ASSERT_EQ(onScreen.textureHandles.at(0).getId(), relaidOut.textureHandles.at(0).getId());
    EXPECT_GT(uploadsAfterNextFrame(relaidOut, *imageManager), uploadsOfOldImage);
}

// A tile laid out before a resize holds a bin of the old size; it must not be patched with the resized pixels.
TEST_F(DynamicTextureAtlasTest, ResizedImageIsNotPatchedIntoBinOfOldSize) {
    auto imageManager = ImageManager::create();
    imageManager->setLoaded(true);
    imageManager->addImage(makeIcon("badge", 0x11));
    layOutIcon(imageManager, "badge");
    auto& onScreen = atlases.back();
    const auto uploadsOfOldImage = uploadsAfterNextFrame(onScreen, *imageManager);

    imageManager->updateImage(makeIcon("badge", 0x22, {20, 20}));

    EXPECT_EQ(uploadsAfterNextFrame(onScreen, *imageManager), uploadsOfOldImage);
}
