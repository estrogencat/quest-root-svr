#pragma once

#include <functional>
#include <string>

// small desktop window for typing in the headset's address.
// on_save runs on the dialog's own thread.
class AddressDialog {
public:
    using SaveFn = std::function<void(const std::string& ip, int port)>;

    // does nothing if it's already open, except bring it to the front
    void Open(const std::string& ip, int port, SaveFn on_save);
    void Close();
    bool IsOpen() const;
};
