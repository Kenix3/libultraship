#include <gtest/gtest.h>
#include "fast/interpreter.h"

// The display-list interpreter normally obtains the animation tick from the host game.
extern "C" int32_t GfxGetCurrentGameTick() {
    return 0;
}

namespace Fast {
TEST(Stereo, ViewportAndPresentation) {
    Interpreter gfx;
    gfx.mGameWindowViewport = { 0, 0, 1920, 1080 };
    for (auto mode : { StereoMode::HalfSBS, StereoMode::FullSBS, StereoMode::HalfTAB, StereoMode::FullTAB }) {
        gfx.SetStereoMode(static_cast<int32_t>(mode));
        gfx.GetStereoEyeViewportDimensions(&gfx.mCurDimensions.width, &gfx.mCurDimensions.height);
        EXPECT_EQ(gfx.mCurDimensions.width, mode == StereoMode::FullSBS ? 960u : 1920u);
        EXPECT_EQ(gfx.mCurDimensions.height, mode == StereoMode::FullTAB ? 540u : 1080u);
        gfx.mStereoLayout = gfx.GetStereoLayout();
        EXPECT_EQ(gfx.mStereoLayout.output_width, mode == StereoMode::HalfSBS ? 3840u : 1920u);
        EXPECT_EQ(gfx.mStereoLayout.output_height, mode == StereoMode::HalfTAB ? 2160u : 1080u);
        EXPECT_FLOAT_EQ(gfx.GetStereoPresentationAspectRatio(), 16.0f / 9.0f);
    }
}

TEST(Stereo, SymmetricBarsAndMinimizedWindow) {
    Interpreter gfx;
    gfx.SetStereoMode(static_cast<int32_t>(StereoMode::FullSBS));
    gfx.mGameWindowViewport = { 0, 0, 1919, 540 };
    gfx.mCurDimensions.width = 720;
    gfx.mCurDimensions.height = 540;
    auto layout = gfx.GetStereoLayout();
    EXPECT_EQ(layout.content_x, 120);
    EXPECT_EQ(layout.eye_width, 960u);
    EXPECT_EQ(layout.content_y, 0);
    gfx.mGameWindowViewport = {};
    uint32_t width, height;
    gfx.GetStereoEyeViewportDimensions(&width, &height);
    EXPECT_EQ(width, 1u);
    EXPECT_EQ(height, 1u);
}

TEST(Stereo, DisabledAndZeroSeparation) {
    Interpreter gfx;
    gfx.SetStereoMode(99);
    EXPECT_FALSE(gfx.IsStereoEnabled());
    gfx.SetStereoMode(static_cast<int32_t>(StereoMode::HalfTAB));
    gfx.SetStereoUiDepth(-30.0f);
    gfx.SetStereoSeparation(0.0f);
    gfx.mStereoEye = StereoEye::Right;
    EXPECT_FLOAT_EQ(gfx.GetStereoUiOffset(), 0.0f);
    gfx.SetStereoSeparation(20.0f);
    auto right = gfx.GetStereoUiOffset();
    gfx.mStereoEye = StereoEye::Left;
    EXPECT_FLOAT_EQ(gfx.GetStereoUiOffset(), -right);
    gfx.mStereoEye = StereoEye::Mono;
    EXPECT_FLOAT_EQ(gfx.GetStereoUiOffset(), 0.0f);
}
} // namespace Fast
