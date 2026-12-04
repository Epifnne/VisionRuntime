#pragma once

#include "exports/businessExports.hpp"
#include "exports/productWorkLifecycle.hpp"
#include "profile/productProfile.hpp"
#include "session/inspectionSession.hpp"

namespace visionService {

struct ProductApplication {
	std::unique_ptr<session::IInspectionSession> session;
	exports::BusinessExports exports;
	std::string expectedManifest;
	/// Optional; retained for the configured lifetime, including core-idle work.
	std::shared_ptr<IProductWorkLifecycle> workLifecycle;
};

using ProductApplicationFactory = std::function<
	visionRuntime::core::Result<ProductApplication>(const profile::ProductProfile&)>;

} // namespace visionService
