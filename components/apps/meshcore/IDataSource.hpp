#pragma once

#include <functional>

template<typename T>
class IDataSource {
public:
    virtual ~IDataSource() = default;

    virtual int getCount() const = 0;
    virtual T *getItem(int index) const = 0;

    virtual void removeItem(int index) = 0;
    virtual void removeItems(const int *indices, int count) = 0;

    virtual void sort(int *indices, int count, int mode) = 0;
    virtual bool filter(int index, int mode) const = 0;

    enum class Direction {
        OLDER,
        NEWER,
    };

    virtual void loadRange(int offset, int count, Direction dir)
    {
        (void)offset;
        (void)count;
        (void)dir;
    }

    using DataChangedCallback = std::function<void()>;

    void setDataChangedCallback(DataChangedCallback cb)
    {
        _data_changed_cb = cb;
    }

protected:
    void notifyDataChanged()
    {
        if (_data_changed_cb) {
            _data_changed_cb();
        }
    }

private:
    DataChangedCallback _data_changed_cb = nullptr;
};
