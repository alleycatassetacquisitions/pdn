#pragma once

/** A wired route to Mission Control. An RDN with a live one is a backhaul root. */
class UplinkInterface {
public:
    /** Lets a driver release the link through this pointer. */
    virtual ~UplinkInterface() = default;

    /** True while the link is up and holds an address, so traffic can leave by it. */
    virtual bool hasAddress() = 0;

    /** Sends this node's own traffic out through the wired link. */
    virtual void makeDefaultRoute() = 0;
};
