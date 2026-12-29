#include "destination.cpp"
#include "tabs.cpp"
#undef NDEBUG // Keep the test checks and their setup calls active in release builds.
#include <cassert>

using namespace cli;

static void cancel_launch(bool disconnected)
{
    Process child({"sleep", "30"});
    child.supervised = true;
    PendingViewer pending;
    auto pid = pending.pid = child.spawn();
    pending.deadline = now() + 30;
    assert(!pending.confirmed(false, false) && pending.pid == pid);
    if (!disconnected)
        pending.deadline = now() - 1;
    assert(!pending.confirmed(disconnected, false));
    assert(!pending.pid && waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD);
}

int main()
{
    binary = "n2t";
    const string uuid = "0123456789abcdef0123456789abcdef";
    {
        Host::Window target;
        assert(!target.single_tab());
        target.bootstrap = 1;
        assert(target.single_tab() && target.checkpoint >= 0);
        assert(saved_groups(target.checkpoint).empty() && !target.single_tab());
    }
    for (bool ro : {false, true}) {
        for (string failure : {"disconnect", "timeout", "rejection", "invalid"}) {
            Host::Window w;
            w.readonly = ro;
            w.popping_out = true;
            if (ro) {
                assert(!w.prepare_popout("12345 " + uuid + " rw"));
                assert(w.popout.empty());
            }
            assert(w.prepare_popout("12345 " + uuid + (ro ? " ro" : " rw")));
            assert(w.popout.size() == 41 && w.popout.front() == (ro ? 'R' : 'P'));
            auto launch = popout_process(w.popout.substr(5), ro);
            assert(launch.args[1] == "attach" && launch.args[2] == "12345");
            assert(has(launch.args, "--read-only") == ro && launch.vars.at("N2T_POPOUT_LAUNCH") == uuid);
            w.events = Fd(check(n2t_tmpfd("events")));
            w.sent = w.popout.size();
            w.received = 1;
            w.new_windows = 1;
            if (failure == "disconnect")
                w.drop_events();
            else if (failure == "timeout") {
                w.popout_deadline = now() - 1;
                w.step_events(obj());
            } else {
                w.received = sizeof w.ack;
                memcpy(w.ack, w.popout.data(), sizeof w.ack);
                w.ack[0] = failure == "rejection" ? 'F' : '?';
                w.acknowledge();
            }
            assert(!w.popping_out && w.popout.empty() && !w.sent && !w.received);
            assert(w.window_seq == 2 && w.new_windows == 1);
            w.sent = w.received = sizeof w.ack;
            w.ack[0] = 'A';
            auto seq = htole32(w.window_seq);
            memcpy(w.ack + 1, &seq, sizeof seq);
            w.acknowledge();
            assert(!w.new_windows && w.window_seq == 3 && !w.sent && !w.received);
        }
    }
    {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        PendingViewer pending;
        pending.confirmation = Fd(pair[0]);
        pending.deadline = now() + 30;
        Fd notify(pair[1]);
        string title;
        assert(!accept_title("bad\ntitle", title, notify));
        assert(title.empty() && !readable(pending.confirmation));
        assert(accept_title("attached", title, notify));
        assert(title == "attached\n" && pending.confirmed(false, true));
    }
    cancel_launch(false);
    cancel_launch(true);
    puts("pop-out bridge tests passed");
}
