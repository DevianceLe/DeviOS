/* cxx/refwrap.h -- reference_wrapper, ref, cref: a reference that can be copied and assigned */
#ifndef _CXX_REFWRAP_H
#define _CXX_REFWRAP_H

#include <type_traits>
#include <cxx/move.h>

namespace std {

template<class _Tp> void __ref_test(__same_type_t<_Tp> &) noexcept;
template<class _Tp> void __ref_test(__same_type_t<_Tp> &&) = delete;
template<class _Tp> class reference_wrapper {
    _Tp *_M_p;
public:
    using type = _Tp;
    template<class _Up, enable_if_t<!is_same_v<__remove_cvref_t<_Up>, reference_wrapper>, int> = 0, class = decltype(std::__ref_test<_Tp>(std::declval<_Up>()))>
    _CXX20C reference_wrapper(_Up &&__u) noexcept(noexcept(std::__ref_test<_Tp>(std::declval<_Up>()))) : _M_p(nullptr) { _Tp &__r = static_cast<_Up &&>(__u); _M_p = __builtin_addressof(__r); }
    reference_wrapper(const reference_wrapper &) = default;
    reference_wrapper &operator=(const reference_wrapper &) = default;
    _CXX20C operator _Tp &() const noexcept { return *_M_p; }
    _CXX20C _Tp &get() const noexcept { return *_M_p; }
    template<class... _Args> _CXX20C invoke_result_t<_Tp &, _Args...> operator()(_Args &&...__args) const noexcept(is_nothrow_invocable_v<_Tp &, _Args...>) { return std::__invoke(*_M_p, static_cast<_Args &&>(__args)...); }
};
template<class _Tp> reference_wrapper(_Tp &) -> reference_wrapper<_Tp>;
template<class _Tp> _CXX20C reference_wrapper<_Tp> ref(_Tp &__t) noexcept { return reference_wrapper<_Tp>(__t); }
template<class _Tp> _CXX20C reference_wrapper<_Tp> ref(reference_wrapper<_Tp> __t) noexcept { return __t; }
template<class _Tp> void ref(const _Tp &&) = delete;
template<class _Tp> _CXX20C reference_wrapper<const _Tp> cref(const _Tp &__t) noexcept { return reference_wrapper<const _Tp>(__t); }
template<class _Tp> _CXX20C reference_wrapper<const _Tp> cref(reference_wrapper<_Tp> __t) noexcept { return __t.get(); }
template<class _Tp> void cref(const _Tp &&) = delete;

}

#endif
