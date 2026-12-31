#ifndef RQE_TESTS_COMMON_CROWDED_DESCRIPTORS_HPP
#define RQE_TESTS_COMMON_CROWDED_DESCRIPTORS_HPP

#include "common/test_helpers.hpp"

#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <unistd.h>

namespace rqe::test {

// Holds every descriptor below FD_SETSIZE while it exists, so a file opened meanwhile gets a number that a plain fd_set cannot hold.
// Programs started meanwhile inherit the descriptors, so the same holds for the files they open.
class CrowdedDescriptors {
public:
    CrowdedDescriptors() {
        rlimit limit{};
        const rlim_t needed = FD_SETSIZE + 128;
        require(getrlimit(RLIMIT_NOFILE, &limit) == 0, "cannot read the limit on descriptors");
        if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < needed) {
            limit.rlim_cur = needed;
            if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
                return;
            }
        }
        while (held_.empty() || held_.back() < FD_SETSIZE) {
            const int descriptor = open("/dev/null", O_RDONLY);
            require(descriptor >= 0, "cannot take the low descriptors");
            held_.push_back(descriptor);
        }
    }
    ~CrowdedDescriptors() {
        for (const int descriptor : held_) {
            close(descriptor);
        }
    }
    CrowdedDescriptors(const CrowdedDescriptors&) = delete;
    CrowdedDescriptors& operator=(const CrowdedDescriptors&) = delete;

    // False where the process may not have that many descriptors, so nothing can go wrong with them either.
    [[nodiscard]] bool possible() const noexcept {
        return !held_.empty();
    }

private:
    std::vector<int> held_;
};

}

#endif
