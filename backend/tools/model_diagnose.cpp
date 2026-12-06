#include "model_diagnostics.h"
#include "virtual_transport.h"

#include <iostream>
#include <random>

int main(int argc, char** argv)
{
    using namespace elevsafe::model;
    const std::string_view option = argc > 1 ? argv[1] : "";
    const bool observe = argc == 4 && std::string_view(argv[3]) == "--observe";
    Command bench = Command::None;
    if (argc == 4 && option == "--timed-bench")
    {
        const std::string_view command = argv[3];
        if (command == "OPEN") bench = Command::Open;
        else if (command == "CLOSE") bench = Command::Close;
        else if (command == "HOLD") bench = Command::Hold;
    }
    if (!((argc == 2 && option == "--virtual") ||
          ((argc == 3 || observe) && option == "--com" && validComPort(argv[2])) ||
          (bench != Command::None && validComPort(argv[2]))))
    {
        std::cerr << "Usage: elevsafe_model_diagnose --com COMn [--observe] | --virtual | --timed-bench COMn OPEN|CLOSE|HOLD\n";
        return 2;
    }
    try
    {
        std::unique_ptr<Transport> port = option == "--virtual" ?
            std::unique_ptr<Transport>(std::make_unique<VirtualTransport>()) : serialTransport(argv[2]);
        diagnoseDevice(*port, static_cast<Id>(std::random_device{}()) | 1u, std::cout, observe, bench);
    }
    catch (const std::exception& e)
    {
        std::cerr << "Diagnostic failed: " << e.what() << '\n';
        return 1;
    }
}
