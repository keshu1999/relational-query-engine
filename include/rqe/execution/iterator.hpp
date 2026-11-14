#ifndef RQE_EXECUTION_ITERATOR_HPP
#define RQE_EXECUTION_ITERATOR_HPP

#include <cstddef>

namespace rqe {

class Row;

class Iterator {
public:
    virtual ~Iterator() = default;

    // Starts a pass and must precede next().
    // Opening an already-open iterator throws std::logic_error.
    // Exhaustion does not close the iterator, and statistics stay cumulative across passes.
    virtual void open() = 0;

    // Returns true with an independently owned row, or false at exhaustion and until the next pass, leaving output unchanged.
    // Calling before open() or after close() throws std::logic_error.
    [[nodiscard]] virtual bool next(Row& output) = 0;

    // Ends the pass and releases its resources.
    // It is required after exhaustion, early termination and failure alike.
    // Safe before open(), after a failed open(), and when already closed.
    virtual void close() = 0;

    // Moves memory this subtree holds between next() calls to temporary storage, without changing its results, so operators beside it can use the memory.
    // Returns the net bytes freed, after any bookkeeping the move keeps, which may fall short of the request or exceed it.
    // By default an iterator holds nothing and frees nothing.
    virtual std::size_t release_memory(std::size_t /*bytes*/) { return 0; }
};

}

#endif
