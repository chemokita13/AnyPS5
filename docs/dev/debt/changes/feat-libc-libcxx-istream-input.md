# libc

## add Functional

- [libc++ basic_istream unformatted input](../../../core/libs/prx/libc/src/LibcxxIstream.cpp) (libc) - The firmware provider and full title execution remain unverified. `~basic_istream()`, `sentry::sentry()`, `get()`, `peek()`, `read()`, `ignore()`, `unget()`, and `putback()` use the [LLVM libc++ 17](https://github.com/llvm/llvm-project/blob/llvmorg-17.0.6/libcxx/include/istream) object layouts (`basic_istream`, `ios_base`, `basic_ios`, `basic_streambuf`) and virtual base offsets. When `sentry` skips whitespace it checks ASCII C whitespace rather than `ctype<char>::is`, and triggering `exceptions()` throws `NotImplemented_nid_no_patch` until `std::__1::ios_base::failure` lands.
