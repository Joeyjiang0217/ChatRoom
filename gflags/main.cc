#include <gflags/gflags.h>
#include <iostream>

using std::cout;
using std::endl;

DEFINE_string(ip, "127.0.0.1", "This is the server's listening address, format: 127.0.0.1");
DEFINE_int32(port, 8080, "This is the server's listening port, format: 8080");
DEFINE_bool(debug_enable, true, "Enable or disable debug mode, format: true or false");



int main(int argc, char* argv[]) {
    // Initialize gflags
    gflags::ParseCommandLineFlags(&argc, &argv, true);

    // Your code here
    std::cout << "Server will start at " << FLAGS_ip << ":" << FLAGS_port << std::endl;
    std::cout << "Debug mode is " << (FLAGS_debug_enable ? "enabled" : "disabled") << std::endl;
    return 0;
}