/* Forced into picotls and ngtcp2's C files under clang-cl: clang without __GNUC__ makes picotls.h use a macro it never defines. */
#if defined(__clang__) && !defined(__GNUC__) && !defined(PTLS_BUILD_ASSERT_EXPR)
#define PTLS_BUILD_ASSERT_EXPR(cond) (sizeof(char[2 * !!(!__builtin_constant_p(cond) || (cond)) - 1]) != 0)
#endif
