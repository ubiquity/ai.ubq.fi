#pragma once
#include "uos/rt/http.hpp"

namespace uos::admin::metered_access {
  rt::Task<rt::Response> handleAdminMeteredAccess(rt::Request request);
}
