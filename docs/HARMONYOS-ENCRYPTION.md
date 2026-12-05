# HarmonyOS PC disk encryption — what is recoverable offline

This note summarises the analysis behind `mount.hmfs`' behaviour on encrypted
data.  It is written for someone who has a broken HarmonyOS PC and its SSD.

## Summary

* `userdata` is f2fs/hmfs with **fscrypt v1** file based encryption
  (`fscrypt=1:aes-256-cts:aes-256-xts` in `vendor/etc/fstab.*`).
* Files carry a 108-byte HarmonyOS-specific fscrypt context; the extra 80 bytes
  are per-file key material wrapped with a **device-bound key held by the TEE**
  (HUKS / HiSEE).
* The per-class master keys (`EL1`…`EL5`) are also wrapped by HUKS and stored on
  disk as opaque key blobs (`/service/el0/storage_daemon/sd/latest/{shield,
  encrypted,sec_discard}`, `/service/el1/<uid>/…`).
* **Therefore:** with only the disk, the TEE-sealed keys cannot be unwrapped.
  `mount.hmfs` can read unencrypted data and *list* encrypted trees, but cannot
  decrypt encrypted file contents.

## What the recovery key actually does

The user-facing "recovery key" (恢复密钥) is 32 characters in 8 dash-separated
groups.  From `librecovery_key_service.z.so` and the on-disk preferences:

1. Strip the dashes; the 32 ASCII bytes are used **directly as an AES-256 key**
   (no hashing, no PBKDF).
2. That key decrypts the `rkc` record stored as plaintext in
   `/data/service/el0/recovery_key_service/recovery_key_service.xml`:

   ```json
   "100rkc": {
     "enc_recovery_key": "<32-byte ciphertext>",
     "gcm_tag": "<16 bytes>",
     "gcm_iv":  "<16 bytes>"
   }
   ```

   AES-256-GCM over the ciphertext with the tag verifies: the recovery key is
   correct (tag forgery probability 2^-128).
3. The plaintext is the **enterprise recovery key**
   (`enterpriseRecoveryKey` in Huawei's Enterprise Data Guard Kit), i.e. the
   key intended to be imported *into the device TEE* to unlock the volume.

Verification is reproducible with the companion script from the recovery
write-up:

```sh
python3 tools/rk_verify.py --xml recovery_key_service.xml
# -> AES-256-GCM 校验通过（tag 验证成功）
# -> 解出的企业恢复密钥 = 20c7e47f...1878263e
```

The enterprise recovery key is **not** itself the fscrypt master key: the class
keys are 64-byte XTS keys and live inside HUKS blobs.  Importing the enterprise
key into the TEE is what makes the device re-derive them.  Offline, on another
machine, it is inert.

## Why the TEE cannot be emulated

* `storage_daemon` imports `HksGenerateKey/HksEncrypt/HksDecrypt`; every key blob
  round-trips through the HUKS service.
* `libpc_encryption_ext_service.z.so` (volume encryption) imports only `Hks*`
  and `TEEC_*`.
* OpenHarmony's `recover_manager.cpp` compiles its recovery path behind
  `RECOVER_KEY_TEE_ENVIRONMENT` and ends in `TEEC_InvokeCommand`.
* The `secure_storage` partition contains 3264-byte key blobs whose magic
  (`EF D1 48 FD 7B 9A 7D 82`) has **no parser anywhere in the mounted firmware** —
  the code that interprets them lives in the secure world.

Binding is to the SoC (the TEE's device key), not to the SSD: moving the disk to
a different HarmonyOS PC does not help, while replacing a broken SSD in the same
machine might.

## What to do instead

1. **If the machine still boots** (even into maintenance/recovery mode):
   HarmonyOS ships `HmRepairAssistant` (`RecoverKeyInputPage`,
   `pcService.recoveryKeyService`) and a maintenance-recovery init profile.  That
   is the intended path: enter the recovery key on the device, unlock, copy data.
2. **Recover the plaintext areas now**: `/service/el0/**` contains, for example,
   virtual-machine images, build outputs, logs and service databases.  A 485 GB
   `vm.qcow2` was fully readable on the reference device.
3. **Cloud escrow**: check `100isExportedToCloud` / `100CloudRKtime` in the
   recovery XML — if the recovery key was escrowed, Huawei support may be able
   to help with an identity-verified request.
4. Only then consider deeper reverse engineering of the TEE (HiSEE/teeos
   partitions + TA images).  That is a research project, not a recovery step.

## Mapping used by `mount.hmfs`

* `i_advise & 0x04` — content is encrypted → `read()` returns `EIO`.
* `i_advise & 0x08` — name is encrypted (in practice HarmonyOS seems to keep
  names in plaintext for many directories; when names are ciphertext they are
  displayed as `enc-<hex>`).
* `-o raw` bypasses the `EIO` and returns ciphertext, for analysis with other
  tools.

This is a deliberate non-goal: `mount.hmfs` will never pretend to decrypt data
it cannot.
