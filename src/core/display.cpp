// SPDX-License-Identifier: EUPL-1.2
#include "display.h"

namespace tb {

DisplayGuard::DisplayGuard(LogFn log) : m_log(std::move(log)) {}

DisplayGuard::~DisplayGuard()
{
    restore();
}

bool DisplayGuard::apply(const Game &, const Version &, QString *)
{
    // Not decided yet (roadmap Phase 5): nothing to apply.
    return true;
}

void DisplayGuard::restore()
{
    if (!m_active)
        return;
    m_active = false;
}

} // namespace tb
