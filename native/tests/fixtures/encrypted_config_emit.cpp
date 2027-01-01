// Domain: native-common
// Synthetic input only. Emits a blob for the pinned Node implementation to read.
#include "lapilli/encrypted_config/blob.h"

#include <iostream>

int main() {
    const lapilli::Json value{{"kind", "synthetic"},
                              {"values", lapilli::Json::array({"日本語", "", 42})}};
    const auto blob = lapilli::encrypted_config::encrypt_json(value, "test-master-合成");
    if (!blob) {
        std::cerr << lapilli::encrypted_config::to_string(blob.error()) << '\n';
        return 1;
    }
    std::cout << lapilli::json::stringify(*blob) << '\n';
}
