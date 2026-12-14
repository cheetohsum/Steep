// No GTK initialization or display. A cancellable supplies the same
// zero-argument GLib signal type that Gtk::Range uses for value changes.
#include "rtgui/delayed.h"
#include "rtengine/editpacing.h"
#include "rtgui/editactivity.h"
#include <giomm/cancellable.h>
#include <giomm/init.h>
#include <chrono>
#include <iostream>
#include <thread>

int main()
{
    Gio::init();
    using namespace rtengine::editpacing;
    if (update(0, 1200) != 40 || update(20, 900) != 35) return 11;
    if (update(35, 15) != 20 || update(150, 500) != 150) return 12;
    if (delay(0) || delay(16) != 12 || delay(40) != 32 || delay(150) != 142) return 13;
    steep::EditActivity activity;
    if (activity.active(1)) return 8;
    activity.note(100);
    if (!activity.active(200099) || activity.active(200100)) return 9;
    activity.note(300000);
    activity.note(400000);
    if (!activity.active(550000) || activity.active(600000)) return 10;
    const auto signal = Gio::Cancellable::create();
    const auto emit = [&]() {
        signal->reset();
        signal->cancel();
    };
    const auto drain = [](int ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        const auto loop = Glib::MainContext::get_default();
        while (loop->iteration(false)) {}
    };

    delayed_helper::maxDelayFloorMs().store(1000);
    int raw = 0, published = 0, last = 0;
    {
        DelayedConnection<> change(4, 12);
        change.setEnginePaced(true);
        change.connect(signal->signal_cancelled(), [&]() {
            ++published;
            last = raw;
        }, [&]() { ++raw; });
        change.beginGesture();
        emit();
        emit();
        drain(35);
        if (raw != 2 || published != 1 || last != 2) return 1;
        emit();
        emit();
        drain(35);
        if (raw != 4 || published != 1) return 2;
        change.finishGesture();
        if (published != 2 || last != 4) return 3;
        change.finishGesture();
        change.beginGesture();
        emit();
        change.finishGesture();
        drain(35);
        if (published != 3 || last != 5) return 4;
        change.beginGesture();
        emit();
        change.cancel();
        change.finishGesture();
        if (published != 3) return 5;
        change.setDelay(0);
        change.beginGesture();
        emit();
        change.finishGesture();
        if (published != 4 || last != 7) return 6;
        change.setDelay(4, 12);
        change.beginGesture();
        emit();
    }
    emit();
    drain(35);
    if (published != 4 || raw != 8) return 7;
    std::cout << "Slider first value, coalescing, release, cancellation, synchronous mode and teardown passed\n";
}
