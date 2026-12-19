import CryptoKit
import Foundation
import StillmicCore
import XCTest

final class AppcastUpdaterTests: XCTestCase {
    func testVerifiesSignedSparkleFeedAndRejectsTampering() throws {
        let privateKey = Curve25519.Signing.PrivateKey()
        let publicKeyBase64 = privateKey.publicKey.rawRepresentation.base64EncodedString()
        let xml = """
        <?xml version="1.0" standalone="yes"?>
        <rss xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle" version="2.0">
            <channel>
                <title>Stillmic</title>
                <item>
                    <title>0.3.0</title>
                    <sparkle:version>102</sparkle:version>
                    <sparkle:shortVersionString>0.3.0</sparkle:shortVersionString>
                    <sparkle:minimumSystemVersion>15.0</sparkle:minimumSystemVersion>
                    <description><![CDATA[<ul><li>Zero-dependency updater.</li><li>Lower idle RAM &amp; wakeups.</li></ul>]]></description>
                    <enclosure url="https://github.com/robin-liquidium/stillmic/releases/download/v0.3.0/Stillmic-0.3.0.dmg" length="12345" type="application/octet-stream" sparkle:edSignature="AAAA"/>
                </item>
            </channel>
        </rss>
        """
        let prefix = Data(xml.utf8)
        let signature = try privateKey.signature(for: prefix).base64EncodedString()
        let signedFeed = Data((xml + "<!-- sparkle-signatures:\nedSignature: \(signature)\nlength: \(prefix.count)\n-->\n").utf8)

        let verifiedBytes = try XCTUnwrap(AppcastVerifier.verifiedFeedBytes(signedFeed, publicKeyBase64: publicKeyBase64))
        XCTAssertEqual(verifiedBytes, prefix)

        var tampered = signedFeed
        tampered[0] ^= 0x01
        XCTAssertNil(AppcastVerifier.verifiedFeedBytes(tampered, publicKeyBase64: publicKeyBase64))

        // Trailing non-whitespace after signature block must be rejected.
        let appended = signedFeed + Data("<evil/>".utf8)
        XCTAssertNil(AppcastVerifier.verifiedFeedBytes(appended, publicKeyBase64: publicKeyBase64))

        let items = try AppcastParser.parse(verifiedBytes)
        XCTAssertEqual(items.count, 1)
        XCTAssertEqual(items[0].build, 102)
        XCTAssertEqual(items[0].shortVersion, "0.3.0")
        XCTAssertEqual(items[0].releaseNotes, "- Zero-dependency updater.\n- Lower idle RAM & wakeups.")
        XCTAssertEqual(items[0].contentLength, 12345)

        let macOS15 = OperatingSystemVersion(majorVersion: 15, minorVersion: 0, patchVersion: 0)
        XCTAssertEqual(AppcastParser.latestEligibleItem(in: items, currentBuild: 101, osVersion: macOS15)?.build, 102)
        XCTAssertNil(AppcastParser.latestEligibleItem(in: items, currentBuild: 102, osVersion: macOS15))
    }

    func testRejectsNonHTTPSEnclosureURL() throws {
        let xml = """
        <?xml version="1.0" standalone="yes"?>
        <rss xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle" version="2.0">
            <channel>
                <item>
                    <sparkle:version>102</sparkle:version>
                    <enclosure url="http://example.com/Stillmic.dmg" length="10" sparkle:edSignature="AAAA"/>
                </item>
            </channel>
        </rss>
        """
        let items = try AppcastParser.parse(Data(xml.utf8))
        XCTAssertTrue(items.isEmpty)
    }

    func testMalformedXMLThrowsParseError() {
        XCTAssertThrowsError(try AppcastParser.parse(Data("<rss><broken>".utf8))) { error in
            XCTAssertEqual(error as? AppcastParseError, .malformedXML)
        }
    }

    func testVerifiesArchiveDataSignature() throws {
        let privateKey = Curve25519.Signing.PrivateKey()
        let publicKeyBase64 = privateKey.publicKey.rawRepresentation.base64EncodedString()
        let payload = Data("stillmic-dmg-bytes".utf8)
        let signature = try privateKey.signature(for: payload).base64EncodedString()

        XCTAssertTrue(AppcastVerifier.verifyArchiveData(payload, signatureBase64: signature, publicKeyBase64: publicKeyBase64))
        XCTAssertFalse(AppcastVerifier.verifyArchiveData(Data("tampered".utf8), signatureBase64: signature, publicKeyBase64: publicKeyBase64))
    }

    func testMinimumSystemVersionComparison() {
        let macOS15_2 = OperatingSystemVersion(majorVersion: 15, minorVersion: 2, patchVersion: 0)
        XCTAssertTrue(AppcastParser.isSystemVersionSupported("15.0", current: macOS15_2))
        XCTAssertTrue(AppcastParser.isSystemVersionSupported("15.2.0", current: macOS15_2))
        XCTAssertFalse(AppcastParser.isSystemVersionSupported("15.3", current: macOS15_2))
        XCTAssertFalse(AppcastParser.isSystemVersionSupported("16.0", current: macOS15_2))
    }
}
