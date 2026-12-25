/* cxx/exc.h -- class exception and terminate, without the rest of <exception> */
#ifndef _CXX_EXC_H
#define _CXX_EXC_H

#include <cxx/config.h>

namespace std {

class exception {
public:
    exception() noexcept {}
    exception(const exception &) noexcept = default;
    exception &operator=(const exception &) noexcept = default;
    virtual ~exception() noexcept;
    virtual const char *what() const noexcept;
};
class bad_exception : public exception {
public:
    ~bad_exception() noexcept override;
    const char *what() const noexcept override;
};

typedef void (*terminate_handler)();
terminate_handler set_terminate(terminate_handler) noexcept;
terminate_handler get_terminate() noexcept;
bool uncaught_exception() noexcept;
int uncaught_exceptions() noexcept;

}

#endif
