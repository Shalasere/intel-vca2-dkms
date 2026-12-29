# Compono VCA2 source archive — 2026-12-28

The active driver and VCAC-SW branches were already backed up to GitHub on December 12. All eight local branch tip trees match the corresponding GitHub branches exactly. Original commit IDs differ; MANIFEST.json records the verified mapping.

This archive preserves the remaining board-local source variants without changing those active branches:

- `src/vca-debug/dmapeek/dmapeek.c`: a distinct development variant from the older src checkout; not a replacement for the current vca2-tools implementation.
- `VCAC-SW/worktree.patch`: three uncommitted edits against the mapped historical base in MANIFEST.json. The changed working-tree files are also saved verbatim. To reconstruct this checkout, check out the mapped base in Shalasere/VCAC-SW-port and apply the patch.

Session notes, debug sources and node-image build logs are already in Shalasere/vca2-tools. Main repositories: Shalasere/intel-vca2-dkms and Shalasere/VCAC-SW-port.

Generated disk images, vendor downloads, private SSH keys and compiled kernel outputs are deliberately excluded. This is a source backup, not a complete machine-image backup. Gitleaks 8.30.1 scanned the staged sources and all three GitHub repository histories with zero findings.
