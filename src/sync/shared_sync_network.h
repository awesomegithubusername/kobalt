#pragma once
#include "platform/api/sync_network.h"
#include <vector>

namespace kobalt::kosync {
// One connection for every action of a screen, such as the Library. Actions
// that ask while it connects wait for the same attempt, and one that ends or
// is replaced leaves it running: cancelling would end the attempt the others,
// or the next tap, depend on.
inline SyncNetworkFactory sharedSyncNetwork(SyncNetworkFactory factory)
{
    if (!factory)
        return {};

    struct State
    {
        std::vector<std::function<void(bool)>> waiting;
        // Destroyed first, before the list its callback reads.
        std::unique_ptr<SyncNetwork> network;
    };

    class Shared final : public SyncNetwork
    {
    public:
        explicit Shared(std::shared_ptr<State> state) : state(std::move(state)) { }

        bool connected() const override { return state->network->connected(); }

        void prepare(bool interactive, std::function<void(bool)> finished) override
        {
            state->waiting.push_back(std::move(finished));
            if (state->waiting.size() > 1)
                return;
            auto *shared = state.get();
            shared->network->prepare(interactive, [shared](bool ready) {
                std::vector<std::function<void(bool)>> waiting;
                waiting.swap(shared->waiting);
                for (const auto &done : waiting)
                    done(ready);
            });
        }

        void cancel() override { }

        void release() override { }

    private:
        std::shared_ptr<State> state;
    };

    auto state = std::make_shared<State>();
    return [factory, state]() -> std::unique_ptr<SyncNetwork> {
        if (!state->network)
            state->network = factory();
        if (!state->network)
            return nullptr;
        return std::make_unique<Shared>(state);
    };
}
} // namespace kobalt::kosync
