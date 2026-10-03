#ifndef RQE_EXECUTION_ITERATOR_HPP
#define RQE_EXECUTION_ITERATOR_HPP

namespace rqe {

class Row;

class Iterator {
    public:
        virtual ~Iterator() = default;

        virtual void open() = 0;
        [[nodiscard]] virtual bool next(Row& output) = 0;
        virtual void close() = 0;
};

}

#endif
