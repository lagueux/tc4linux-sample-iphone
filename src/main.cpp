#include "iphone_file_system.hpp"

int main() {
    auto server = tc4::sample::iphone::makeIPhonePluginServer();
    return server.run();
}
