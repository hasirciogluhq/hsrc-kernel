#include <stdatomic.h>
#include <stdint.h>

void atomic_inc32(_Atomic uint32_t *counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_seq_cst);
}

uint32_t atomic_fetch_add32(_Atomic uint32_t *ptr, uint32_t val) {
  return atomic_fetch_add_explicit(ptr, val, memory_order_seq_cst);
}

int atomic_cas32(_Atomic uint32_t *ptr, uint32_t expected, uint32_t desired) {
  return atomic_compare_exchange_strong_explicit(
      ptr, &expected, desired, memory_order_seq_cst, memory_order_seq_cst);
}
