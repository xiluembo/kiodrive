# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# This file is part of KIODrive.
# See LICENSE / LICENSES/LGPL-3.0-or-later.txt.

add_subdirectory(auto)

if(WIN32)
    # The interactive Windows suite is opt-in, never part of an unattended ctest.
    add_executable(KIODrive.E2EProvider EXCLUDE_FROM_ALL windows/provider.cpp)
    target_link_libraries(KIODrive.E2EProvider PRIVATE kiodrive_sync)
    set_target_properties(KIODrive.E2EProvider PROPERTIES WIN32_EXECUTABLE FALSE)
endif()
