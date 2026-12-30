# Third-party dependencies

The west workspace checks out
[Space Inventor libparam](https://github.com/spaceinventor/libparam) at
`third_party/libparam`, from the K-FSW fork. `k-fsw/west.yml` pins the revision;
the source is not vendored into this repository. Upstream uses the MIT license. Run `west update libparam` from
the workspace root to populate or refresh the checkout.
