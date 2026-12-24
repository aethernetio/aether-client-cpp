// Focused fixture has telemetry disabled and links no persistence backend.
#include "aether/aether_tele.h"

namespace ae {
std::shared_ptr<tele::raw::IBackend> MakeAetherTelemetryBackend() { return {}; }
}  // namespace ae
