#pragma once

class IListPolicy {
public:
    virtual ~IListPolicy() = default;

    virtual bool preserveAnchorOnPrepend() const
    {
        return false;
    }

    virtual bool showUnreadMarker() const
    {
        return false;
    }
};
