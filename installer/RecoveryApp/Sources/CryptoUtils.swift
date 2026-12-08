// CryptoUtils.swift - Streaming SHA-256 via CommonCrypto (libSystem only, ZERO CryptoKit!).
// SPDX-License-Identifier: MIT

import CommonCrypto
import Darwin
import Foundation

enum CryptoUtils {
    private static let chunkSize = 1024 * 1024 // 1 MiB streaming buffer

    /// Compute lowercase hex SHA-256 of a regular file using CommonCrypto (RecoveryOS-safe).
    static func sha256Hex(ofFileAt url: URL) throws -> String {
        let path = url.path
        var st = stat()
        guard lstat(path, &st) == 0 else {
            throw RecoveryError.payloadMissing(path: path)
        }
        // Reject devices, FIFOs, sockets, and directories; allow regular files (symlinks resolved earlier).
        if (st.st_mode & S_IFMT) != S_IFREG {
            throw RecoveryError.unsafePath(path: path, reason: "Payload must be a regular file.")
        }

        let fd = open(path, O_RDONLY)
        guard fd >= 0 else {
            let msg = String(cString: strerror(errno))
            throw RecoveryError.payloadMissing(path: "\(path) (\(msg))")
        }
        defer { close(fd) }

        var ctx = CC_SHA256_CTX()
        CC_SHA256_Init(&ctx)

        let buffer = UnsafeMutableRawPointer.allocate(byteCount: chunkSize, alignment: 16)
        defer { buffer.deallocate() }

        while true {
            let bytesRead = read(fd, buffer, chunkSize)
            if bytesRead > 0 {
                CC_SHA256_Update(&ctx, buffer, CC_LONG(bytesRead))
            } else if bytesRead == 0 {
                break
            } else {
                if errno == EINTR { continue }
                let msg = String(cString: strerror(errno))
                throw RecoveryError.payloadMissing(path: "\(path) (read error: \(msg))")
            }
        }

        var digest = [UInt8](repeating: 0, count: Int(CC_SHA256_DIGEST_LENGTH))
        CC_SHA256_Final(&digest, &ctx)
        return hexString(digest)
    }

    static func sha256Hex(of data: Data) -> String {
        var digest = [UInt8](repeating: 0, count: Int(CC_SHA256_DIGEST_LENGTH))
        data.withUnsafeBytes { rawBuf in
            if let base = rawBuf.baseAddress {
                _ = CC_SHA256(base, CC_LONG(data.count), &digest)
            } else {
                var empty: UInt8 = 0
                _ = CC_SHA256(&empty, 0, &digest)
            }
        }
        return hexString(digest)
    }

    private static func hexString(_ bytes: [UInt8]) -> String {
        let hexChars: [UInt8] = Array("0123456789abcdef".utf8)
        var out = [UInt8]()
        out.reserveCapacity(bytes.count * 2)
        for b in bytes {
            out.append(hexChars[Int(b >> 4)])
            out.append(hexChars[Int(b & 0x0F)])
        }
        return String(bytes: out, encoding: .ascii) ?? ""
    }
}
