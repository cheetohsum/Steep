// Export queue preview scheduling. Callers serialize viewport changes,
// worker handoff and publication with the same mutex.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <unordered_map>
#include <utility>
#include <vector>

namespace steep
{

// The queued idle always targets the latest job. An entry can disappear
// before GTK runs it, so the handoff never carries an entry pointer.
class QueueProgressDamage
{
public:
    bool request(std::uint64_t job)
    {
        return pending_.exchange(job) == 0;
    }

    std::uint64_t take()
    {
        return pending_.exchange(0);
    }

private:
    std::atomic<std::uint64_t> pending_{0};
};

// Visit the nearest edge first in each direction. Never walk the rest
// of the queue, even when a zoomed-out viewport has many rows.
template<class Visit>
void queuePreviewNeighbors(std::size_t count, std::size_t first, std::size_t last,
                           std::size_t visible, Visit visit)
{
    if (!visible || first > last || last >= count) {
        return;
    }
    const auto reach = std::min<std::size_t>(16, (visible + 1) / 2);
    for (std::size_t i = 1; i <= reach; ++i) {
        if (i < count - last) {
            visit(last + i);
        }
        if (i <= first) {
            visit(first - i);
        }
    }
}

struct QueuePreviewTarget {
    int height;
    int scale;
    int interpolation;

    bool operator==(const QueuePreviewTarget& other) const
    {
        return height == other.height && scale == other.scale && interpolation == other.interpolation;
    }
};

struct QueuePreviewResult {
    int width = 0;
    std::vector<unsigned char> pixels;
};

template<class Inputs>
class QueuePreviewJobs final
{
public:
    using Id = std::uint64_t;
    struct Job {
        Id id;
        std::uint64_t generation;
        QueuePreviewTarget target;
        Inputs inputs;
    };

    void beginViewport() { ++frame_; }

    // Request missing visible entries, then their neighbors. Splicing a
    // pending request to the tail in visit order also promotes it when it
    // scrolls into view, without interrupting an identical active render.
    QueuePreviewResult request(Id id, QueuePreviewTarget target, const Inputs& inputs, bool visible)
    {
        auto it = entries_.find(id);
        if (it != entries_.end() && !(it->second.job.target == target)) {
            erase(it);
            it = entries_.end();
        }
        if (it == entries_.end()) {
            pending_.push_back(id);
            entries_.emplace(id, Entry{{id, ++generation_, target, inputs}, frame_, visible,
                                        std::prev(pending_.end()), Phase::Pending, {}});
            return {};
        }

        auto& entry = it->second;
        entry.frame = frame_;
        entry.visible = visible;
        if (entry.phase == Phase::Pending) {
            pending_.splice(pending_.end(), pending_, entry.position);
        } else if (entry.phase == Phase::Ready) {
            auto result = std::move(entry.result);
            entries_.erase(it);
            return result;
        }
        return {};
    }

    void endViewport()
    {
        // Only missing previews in the previous/current viewport have
        // records. Failed renders stay dormant until the target changes or
        // the entry leaves the viewport, avoiding an endless repaint loop.
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.frame != frame_) {
                erase(it++);
            } else {
                ++it;
            }
        }
    }

    void cancel(Id id)
    {
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            erase(it);
        }
    }

    bool pending() const { return !pending_.empty(); }

    Job take()
    {
        auto& entry = entries_.at(pending_.front());
        pending_.pop_front();
        entry.phase = Phase::Active;
        return entry.job;
    }

    bool finish(const Job& job, QueuePreviewResult result)
    {
        auto it = entries_.find(job.id);
        if (it == entries_.end() || it->second.job.generation != job.generation
                || it->second.phase != Phase::Active) {
            return false;
        }
        if (result.pixels.empty()) {
            it->second.phase = Phase::Failed;
            return false;
        }
        it->second.phase = Phase::Ready;
        it->second.result = std::move(result);
        return it->second.visible;
    }

private:
    enum class Phase { Pending, Active, Ready, Failed };
    struct Entry {
        Job job;
        std::uint64_t frame;
        bool visible;
        std::list<Id>::iterator position;
        Phase phase;
        QueuePreviewResult result;
    };
    using Index = std::unordered_map<Id, Entry>;
    Index entries_;
    std::list<Id> pending_;
    std::uint64_t generation_ = 0;
    std::uint64_t frame_ = 0;

    void erase(typename Index::iterator it)
    {
        if (it->second.phase == Phase::Pending) {
            pending_.erase(it->second.position);
        }
        entries_.erase(it);
    }
};

}
