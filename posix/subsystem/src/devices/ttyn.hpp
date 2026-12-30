#pragma once

#include "../device.hpp"
#include <protocols/fs/server.hpp>

std::shared_ptr<UnixDevice> createTTYNDevice(int n);
protocols::fs::OpenResult openActiveVt();
