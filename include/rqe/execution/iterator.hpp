#ifndef RQE_EXECUTION_ITERATOR_HPP
#define RQE_EXECUTION_ITERATOR_HPP

namespace rqe {

class Row;

class Iterator {
    public:
        virtual ~Iterator() = default;

        // Starts execution from the beginning. Call before next().
        // Opening an already-open iterator throws std::logic_error without restarting it.
        // Exhaustion does not implicitly close the iterator.
        // After close(), open() starts a new pass. Statistics remain cumulative.
        virtual void open() = 0;

        // Returns true and replaces output with an independently owned row.
        // Returns false at exhaustion, leaving output unchanged
        // Subsequent calls remain false until close()/open() starts a new pass.
        // Calling before open() or after close() throws std::logic_error.
        [[nodiscard]] virtual bool next(Row& output) = 0;

        // Ends execution and releases resources for the current pass.
        // Safe before open(), after a failed open(), and when already closed.
        // Call on early termination and execution failure as well as exhaustion.
        // Does not reset accumulated execution statistics.
        virtual void close() = 0;
};

}

#endif
