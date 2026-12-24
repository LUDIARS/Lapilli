// Domain: service-connection
#include "lapilli/service/setup.hpp"

namespace lapilli::service {

std::string_view to_string(SetupError error) {
    switch (error) {
    case SetupError::none: return "none";
    case SetupError::peer_check: return "peer_check";
    case SetupError::certificate: return "certificate";
    case SetupError::private_key: return "private_key";
    case SetupError::key_mismatch: return "key_mismatch";
    case SetupError::tls: return "tls";
    case SetupError::limits: return "limits";
    case SetupError::operations: return "operations";
    case SetupError::verifier: return "verifier";
    case SetupError::address: return "address";
    case SetupError::listen: return "listen";
    }
    return "unknown";
}

} // namespace lapilli::service
