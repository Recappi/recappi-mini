import Foundation
import XCTest
@testable import RecappiMini

final class SentryHangRegressionTests: XCTestCase {
    private static let sampleSession = UserSession(
        userId: "user_abc",
        email: "user@example.com",
        name: "Test User",
        imageURL: nil,
        expiresAt: "2026-12-31T00:00:00Z",
        backendOrigin: "https://recordmeet.ing"
    )

    func testShouldReuseVerifiedSessionHonorsTTLOriginAndForceRefresh() {
        let verifiedAt = Date(timeIntervalSince1970: 1_700_000_000)

        XCTAssertTrue(
            AuthSessionStore.shouldReuseVerifiedSession(
                currentSession: Self.sampleSession,
                hasBearerToken: true,
                verifiedOrigin: "https://recordmeet.ing",
                requestedOrigin: "https://recordmeet.ing/",
                verifiedAt: verifiedAt,
                now: verifiedAt.addingTimeInterval(60),
                ttl: 300,
                forceRefresh: false
            )
        )

        XCTAssertFalse(
            AuthSessionStore.shouldReuseVerifiedSession(
                currentSession: Self.sampleSession,
                hasBearerToken: true,
                verifiedOrigin: "https://recordmeet.ing",
                requestedOrigin: "https://recordmeet.ing",
                verifiedAt: verifiedAt,
                now: verifiedAt.addingTimeInterval(300),
                ttl: 300,
                forceRefresh: false
            )
        )

        XCTAssertFalse(
            AuthSessionStore.shouldReuseVerifiedSession(
                currentSession: Self.sampleSession,
                hasBearerToken: true,
                verifiedOrigin: "https://recordmeet.ing",
                requestedOrigin: "https://staging.recordmeet.ing",
                verifiedAt: verifiedAt,
                now: verifiedAt.addingTimeInterval(10),
                ttl: 300,
                forceRefresh: false
            )
        )

        XCTAssertFalse(
            AuthSessionStore.shouldReuseVerifiedSession(
                currentSession: Self.sampleSession,
                hasBearerToken: true,
                verifiedOrigin: "https://recordmeet.ing",
                requestedOrigin: "https://recordmeet.ing",
                verifiedAt: verifiedAt,
                now: verifiedAt.addingTimeInterval(10),
                ttl: 300,
                forceRefresh: true
            )
        )

        XCTAssertFalse(
            AuthSessionStore.shouldReuseVerifiedSession(
                currentSession: nil,
                hasBearerToken: true,
                verifiedOrigin: "https://recordmeet.ing",
                requestedOrigin: "https://recordmeet.ing",
                verifiedAt: verifiedAt,
                now: verifiedAt.addingTimeInterval(10),
                ttl: 300,
                forceRefresh: false
            )
        )
    }

    func testReportedUserIdentityGateDeduplicatesRepeatedWrites() {
        var gate = ReportedUserIdentityGate()

        XCTAssertFalse(gate.clearUser())
        XCTAssertTrue(gate.setUser("user_1"))
        XCTAssertFalse(gate.setUser("user_1"))
        XCTAssertTrue(gate.setUser("user_2"))
        XCTAssertFalse(gate.setUser("user_2"))
        XCTAssertTrue(gate.clearUser())
        XCTAssertFalse(gate.clearUser())
        XCTAssertTrue(gate.setUser("user_2"))
    }

    func testClientDNSFailuresDoNotCaptureSentryErrors() {
        XCTAssertFalse(
            SentryReporter.shouldCaptureDiagnosticError(
                level: "error",
                category: "network",
                message: "request.failed method=GET path=/api/auth/get-session attempts=3 domain=NSURLErrorDomain code=\(NSURLErrorCannotFindHost) message=A server with the specified hostname could not be found."
            )
        )
        XCTAssertFalse(
            SentryReporter.shouldCaptureDiagnosticError(
                level: "error",
                category: "network",
                message: "request.failed method=GET path=/api/recordings attempts=3 domain=NSURLErrorDomain code=\(NSURLErrorDNSLookupFailed) message=DNS lookup failed"
            )
        )
    }

    @MainActor
    func testTranscriptDisplayPresentationTimecodeAndSpeakerIndex() throws {
        XCTAssertEqual(TranscriptResponse.timecode(0), "0:00")
        XCTAssertEqual(TranscriptResponse.timecode(65_000), "1:05")
        XCTAssertEqual(TranscriptResponse.timecode(3_661_000), "1:01:01")
        XCTAssertEqual(TranscriptResponse.timeMarker(startMs: 5_000, endMs: 65_000), "0:05-1:05")

        let json = """
        {
          "id": "tr_perf_1",
          "text": "hello world",
          "segments": [
            { "startMs": 0, "endMs": 5000, "speaker": "Alice", "text": "First line" },
            { "startMs": 5000, "endMs": 10000, "speaker": "Bob", "text": "Second line" },
            { "startMs": 10000, "endMs": 15000, "speaker": "Alice", "text": "Third line" }
          ]
        }
        """
        let transcript = try JSONDecoder().decode(TranscriptResponse.self, from: Data(json.utf8))
        let first = CloudTranscriptDisplayCache.shared.presentation(for: transcript)
        let second = CloudTranscriptDisplayCache.shared.presentation(for: transcript)

        XCTAssertEqual(first, second)
        XCTAssertEqual(first.rows.count, 3)
        XCTAssertEqual(first.rows[0].marker, "0:00-0:05")
        XCTAssertEqual(first.speakerOrder, ["Alice", "Bob"])
        XCTAssertEqual(first.speakerIndexByRawName["Alice"], 0)
        XCTAssertEqual(first.speakerIndexByRawName["Bob"], 1)
    }

    @MainActor
    func testJobDiscoveryPollSkipsWhenWindowHidden() async {
        let recording = CloudRecording(
            id: "rec_hidden_poll",
            userId: "user_1",
            title: "Sync",
            summaryTitle: nil,
            sourceTitle: nil,
            sourceAppName: nil,
            sourceAppBundleID: nil,
            r2Key: "recordings/user_1/rec_hidden_poll.m4a",
            r2UploadId: nil,
            status: .ready,
            sizeBytes: 128,
            durationMs: 10_000,
            sampleRate: nil,
            channels: nil,
            contentType: "audio/aac",
            activeTranscriptId: nil,
            createdAt: Date(),
            updatedAt: nil
        )
        let store = CloudLibraryStore()
        store.recordings = [recording]
        store.selectedRecordingID = recording.id

        var sleepDurations: [Duration] = []
        let task = Task { @MainActor in
            await store.pollSelectedRecordingJobDiscovery(
                shouldPoll: { false },
                sleep: { duration in
                    sleepDurations.append(duration)
                    withUnsafeCurrentTask { $0?.cancel() }
                }
            )
        }
        await task.value

        XCTAssertEqual(sleepDurations, [.seconds(15)])
        XCTAssertNil(store.transcriptionJobsByRecordingID[recording.id])
    }
}
