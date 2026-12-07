// Standalone differential test for the external Accel-Sim request router.
// Compile this test TU with GCC -fno-access-control to inspect both queues
// and grants after each cycle without adding test accessors to the simulator.
#include "local_interconnect.h"
#include "replay_probe.h"
#include <cassert>
#include <cstdint>
#ifdef NDEBUG
#error "Compile the differential router test with assertions enabled"
#endif

ReplayProbe probe;

static void same_queue(std::queue<xbar_router::Packet> left,
                       std::queue<xbar_router::Packet> right) {
  assert(left.size() == right.size());
  while (!left.empty()) {
    assert(left.front().data == right.front().data);
    assert(left.front().output_deviceID == right.front().output_deviceID);
    left.pop();
    right.pop();
  }
}

static void compare(const xbar_router &a, const xbar_router &b) {
  assert(a.next_node == b.next_node && a.grant_cycles_count == b.grant_cycles_count);
  assert(a.cycles == b.cycles && a.packets_num == b.packets_num);
  assert(a.conflicts == b.conflicts && a.conflicts_util == b.conflicts_util);
  assert(a.cycles_util == b.cycles_util && a.reqs_util == b.reqs_util);
  assert(a.in_buffer_util == b.in_buffer_util && a.out_buffer_util == b.out_buffer_util);
  assert(a.in_buffer_full == b.in_buffer_full && a.out_buffer_full == b.out_buffer_full);
  for (unsigned i = 0; i < a.in_buffers.size(); ++i) {
    same_queue(a.in_buffers[i], b.in_buffers[i]);
    same_queue(a.out_buffers[i], b.out_buffers[i]);
  }
}

int main() {
  probe.audit = true;
  for (unsigned grant : {1u, 2u, 4u}) {
    for (const char *mode : {"1", "2"}) {
      probe.reused[0] = probe.reused[1] = 0;
      inct_config config{16, 1, 2, iSLIP, 0, grant};
      setenv("HBF_ICNT_REUSE", "0", 1);
      xbar_router reference(0, REQ_NET, 4, 2, config);
      setenv("HBF_ICNT_REUSE", mode, 1);
      xbar_router fast(0, REQ_NET, 4, 2, config);
      std::uintptr_t serial = 0;
      for (unsigned cycle = 0; cycle < 650; ++cycle) {
        // Build contending queues, then let both output ports drain.
        if (cycle >= 10 && cycle < 390 && cycle % 5 == 0) {
          unsigned source = (cycle / 5) % 4;
          unsigned dest = 4 + (cycle / 30) % 2;
          bool can_push = reference.Has_Buffer_In(source, 1, true);
          assert(can_push == fast.Has_Buffer_In(source, 1, true));
          if (can_push) {
            void *token = reinterpret_cast<void *>(++serial);
            reference.Push(source, dest, token, 1);
            fast.Push(source, dest, token, 1);
          }
        }
        for (unsigned port = 4; port < 6; ++port) {
          if (cycle > 390 || cycle % (port == 4 ? 17 : 23) == 0)
            assert(reference.Pop(port) == fast.Pop(port));
        }
        reference.Advance();
        fast.Advance();
        compare(reference, fast);
      }
      assert(!reference.Busy() && !fast.Busy());
      assert(probe.reused[1] > 0 && (probe.reused[0] > 0) == (*mode == '1'));
      std::cout << "grant=" << grant << " mode=" << mode << " cycles=650 blocked="
                << probe.reused[1] << " empty=" << probe.reused[0] << '\n';
    }
  }
}

