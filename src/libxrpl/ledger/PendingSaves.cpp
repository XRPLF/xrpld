#include <xrpl/ledger/PendingSaves.h>

#include <xrpl/protocol/Protocol.h>

#include <map>
#include <mutex>

namespace xrpl {

bool
PendingSaves::startWork(LedgerIndex seq)
{
    auto map = map_.lock();

    auto const it = map->find(seq);

    if ((it == map->end()) || it->second)
    {
        // Work done or another thread is doing it.
        return false;
    }

    it->second = true;
    return true;
}

void
PendingSaves::finishWork(LedgerIndex seq)
{
    map_.lock()->erase(seq);
    await_.notify_all();
}

bool
PendingSaves::scheduleWork(LedgerIndex seq)
{
    return map_.lock()->try_emplace(seq, false).second;
}

void
PendingSaves::claimWork(LedgerIndex seq)
{
    auto map = map_.lock<std::unique_lock>();
    while (true)
    {
        auto const [it, inserted] = map->try_emplace(seq, true);
        if (inserted || !it->second)
        {
            // Nobody was saving it, or it was scheduled but not dispatched.
            it->second = true;
            return;
        }

        // Already in progress, wait for that save to finish.
        await_.wait(map);
    }
}

std::map<LedgerIndex, bool>
PendingSaves::getSnapshot() const
{
    return *map_.lock();
}

}  // namespace xrpl
