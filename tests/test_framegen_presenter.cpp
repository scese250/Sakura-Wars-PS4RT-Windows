// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "ffx_vk_framegeneration_presenter.h"
#include "ps4rt_settings.h"

namespace {

struct FakeSwapchain {
    uint32_t next_index = 0;
    VkResult first_result = VK_SUCCESS;
    VkResult second_result = VK_SUCCESS;
    uint32_t calls = 0;
};

VkResult FakeAcquire(void* user_data, VkSemaphore, uint32_t* out_index) {
    auto* sc = static_cast<FakeSwapchain*>(user_data);
    const uint32_t call = sc->calls++;
    const VkResult res = (call == 0) ? sc->first_result : sc->second_result;
    if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) {
        *out_index = sc->next_index++;
    }
    return res;
}

void TestPresenterPolicy() {
    const VkPresentModeKHR modes[] = {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                                      VK_PRESENT_MODE_FIFO_KHR};
    assert(ffxVkFrameGenerationSelectPresentMode(true, false, modes, 3) == VK_PRESENT_MODE_FIFO_KHR);
    assert(ffxVkFrameGenerationRequestedImageCount(2, 0, true) == 4);
    assert(ffxVkFrameGenerationRequestedImageCount(2, 3, true) == 3);
    assert(ffxVkFrameGenerationTransitionNeedsQuiescence(false, true));
    assert(!ffxVkFrameGenerationTransitionNeedsQuiescence(true, true));

    // Normal generated -> real pair.
    FakeSwapchain sc{};
    FfxVkFrameGenerationAcquiredPair pair{};
    const VkResult res = ffxVkFrameGenerationAcquirePair(
        FakeAcquire, &sc, reinterpret_cast<VkSemaphore>(1), reinterpret_cast<VkSemaphore>(2), 4,
        &pair);
    assert(res == VK_SUCCESS);
    assert(pair.paired);
    assert(pair.generatedImageIndex == 0 && pair.realImageIndex == 1);

    FfxVkFrameGenerationPresentPlan plan{};
    assert(ffxVkFrameGenerationBuildPresentPlan(&pair, true, false, &plan));
    assert(plan.slotCount == 2);
    assert(plan.slots[0].useInterpolatedScene);
    assert(!plan.slots[1].useInterpolatedScene);

    // Reset frame: both acquired images presented, but slot 0 uses real scene.
    assert(ffxVkFrameGenerationBuildPresentPlan(&pair, true, true, &plan));
    assert(plan.slotCount == 2);
    assert(!plan.slots[0].useInterpolatedScene);
    assert(!plan.slots[1].useInterpolatedScene);

    // Second acquire fails: 1-slot fallback preserves first acquired image.
    FakeSwapchain sc_fail{.next_index = 0, .first_result = VK_SUCCESS, .second_result = VK_ERROR_OUT_OF_DATE_KHR};
    FfxVkFrameGenerationAcquiredPair pair_fail{};
    const VkResult fail_res = ffxVkFrameGenerationAcquirePair(
        FakeAcquire, &sc_fail, reinterpret_cast<VkSemaphore>(3), reinterpret_cast<VkSemaphore>(4), 4,
        &pair_fail);
    assert(fail_res == VK_ERROR_OUT_OF_DATE_KHR);
    assert(pair_fail.generatedImageAcquired && !pair_fail.paired);
    assert(ffxVkFrameGenerationBuildPresentPlan(&pair_fail, true, false, &plan));
    assert(plan.slotCount == 1);
    assert(!plan.slots[0].useInterpolatedScene);
}

void TestSettingsPersistence() {
    const auto path = std::filesystem::temp_directory_path() / "ps4rt_fg_test.ini";
    {
        std::ofstream out(path);
        out << "frame_gen=1\n";
    }
    const std::string path_str = path.string();
#ifdef _WIN32
    _putenv_s("PS4RT_CONFIG", path_str.c_str());
    _putenv_s("PS4RT_FRAME_GEN", "");
#else
    setenv("PS4RT_CONFIG", path_str.c_str(), 1);
    unsetenv("PS4RT_FRAME_GEN");
#endif
    Ps4RtSettings::Load();
    assert(Ps4RtSettings::Get().frame_gen.load() == true);

    Ps4RtSettings::Get().frame_gen = false;
    Ps4RtSettings::Save();
    Ps4RtSettings::Load();
    assert(Ps4RtSettings::Get().frame_gen.load() == false);

#ifdef _WIN32
    _putenv_s("PS4RT_FRAME_GEN", "1");
#else
    setenv("PS4RT_FRAME_GEN", "1", 1);
#endif
    Ps4RtSettings::Load();
    assert(Ps4RtSettings::Get().frame_gen.load() == true);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

int main() {
    TestPresenterPolicy();
    TestSettingsPersistence();
    std::printf("framegen-presenter-test: PASS\n");
    return 0;
}
