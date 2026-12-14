// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

namespace chatterino {

/// Starts a watchdog when ALPHARINO_STALL_LOG is set to "1" or a file path.
/// The watchdog logs GUI-thread gaps over 50 ms. No-op when the variable is unset.
void startGuiStallMonitor();

/// Names the work currently running on the GUI thread. Nested, GUI thread only.
/// Cheap when the monitor is not running.
class GuiStallScope
{
public:
    explicit GuiStallScope(const char *name);
    ~GuiStallScope();

    GuiStallScope(const GuiStallScope &) = delete;
    GuiStallScope &operator=(const GuiStallScope &) = delete;

private:
    bool pushed_{false};
};

}  // namespace chatterino
