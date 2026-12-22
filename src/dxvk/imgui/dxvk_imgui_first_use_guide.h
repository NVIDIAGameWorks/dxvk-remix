/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/
#pragma once

#include "../../util/rc/util_rc.h"
#include "../../util/rc/util_rc_ptr.h"
#include "../rtx_render/rtx_imgui.h"
#include "imgui.h"

namespace dxvk {

  class ImGuiFirstUseGuide : public RcObject {
  public:
    RTX_OPTION("rtx.gui", RemixGui::WindowAnchorMode, firstUseGuideAnchor, RemixGui::WindowAnchorMode::Center,
               "Sets where the Welcome to RTX Remix window appears on screen.\n"
               "0: Center, 1: Top, 2: Top Right, 3: Right, 4: Bottom Right, 5: Bottom, 6: Bottom Left, 7: Left, 8: Top Left.");

    ImGuiFirstUseGuide() { }

    ImGuiFirstUseGuide(const ImGuiFirstUseGuide& other) = delete;
    ImGuiFirstUseGuide(const ImGuiFirstUseGuide&& other) = delete;

    // Returns true if the first-use guide should be shown on startup.
    // Call once during init, before the first frame.
    static bool shouldShow();

    // Renders the first-use guide popup. Returns true when the user closes the guide.
    bool show(ImFont* boldFont);

    // Renders the permission checkboxes (crash + performance reporting).
    // Used by the popup and by the User Menu's Permissions tab.
    static void showPermissionsUI();
  };

}
