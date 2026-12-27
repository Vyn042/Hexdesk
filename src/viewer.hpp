#pragma once
#include <atomic>
#include <functional>
#include <string>

#include "net.hpp"
#include "people.hpp"

namespace hexdesk {

class Rendezvous;

struct ViewerParams {
    std::string target;
    PeerId person;
    std::shared_ptr<People> people;
    std::shared_ptr<Rendezvous> rendezvous;
    bool sound = false;
    std::string name;
    const std::atomic<bool>* cancel = nullptr;
};

int run_viewer(const ViewerParams& p, const std::function<void(const std::string&, const std::string&)>& status);

}
