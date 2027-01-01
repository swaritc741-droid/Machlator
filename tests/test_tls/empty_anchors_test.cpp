// SecTrustSetAnchorCertificates distinguishes NULL from an empty array. NULL puts the system's roots back;
// an empty array is still the caller's anchor list, so only its (empty) set of anchors counts. The decisions are
// asked through the small state fake below, which mirrors sec_trust_set_anchors / sec_trust_set_anchors_only in
// runtime/frameworks/frameworks_net.inl.

#include "frameworks/host_net_util.hpp"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

struct Trust {
    bool anchors_only = false;

    void set_anchors(const void* anchors, size_t count) {
        anchors_only = machlator::frameworks::net::sec_trust_anchors_only_after_set(
            machlator::frameworks::net::sec_trust_anchor_set(anchors, count));
    }
    void set_only(bool only) { anchors_only = only; }
};

}  // namespace

int main() {
    using machlator::frameworks::net::SecTrustAnchorSet;
    using machlator::frameworks::net::sec_trust_anchor_set;

    int certificate = 0;
    check(sec_trust_anchor_set(nullptr, 0) == SecTrustAnchorSet::kNull, "NULL anchors are NULL");
    check(sec_trust_anchor_set(&certificate, 0) == SecTrustAnchorSet::kEmpty, "an array without certificates is empty");
    check(sec_trust_anchor_set(&certificate, 1) == SecTrustAnchorSet::kNonEmpty, "a certificate is a nonempty anchor list");

    Trust empty;
    empty.set_anchors(&certificate, 0);
    check(empty.anchors_only, "an empty anchor array means only its anchors count (none do)");
    empty.set_only(false);
    check(!empty.anchors_only, "SecTrustSetAnchorCertificatesOnly(false) after it allows the system's roots again");
    empty.set_only(true);
    check(empty.anchors_only, "SecTrustSetAnchorCertificatesOnly(true) still restricts the trust");
    empty.set_anchors(nullptr, 0);
    check(!empty.anchors_only, "NULL anchors put the system's roots back");

    Trust nonempty;
    nonempty.set_anchors(&certificate, 1);
    check(nonempty.anchors_only, "a nonempty anchor array means only its anchors count");
    nonempty.set_only(false);
    check(!nonempty.anchors_only, "the explicit Only(false) override works after a nonempty array too");

    std::printf("sec trust anchor state: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
