import Foundation
import Security

@MainActor
final class AuthSessionStore: ObservableObject {
    static let shared = AuthSessionStore()

    @Published private(set) var authStatus: AuthStatus
    @Published private(set) var authStatusDetail: String?
    @Published private(set) var authFlowPhase: AuthFlowPhase?

    private let defaults = UserDefaults.standard
    private let keychain = KeychainAuthStore()
    private let developmentStore = DevelopmentAuthStore()
    private let uiTestMode = UITestModeConfiguration.shared
    private var uiTestBearerToken: String?
    private var cachedBearerToken: String?
    private var hasLoadedBearerTokenCache = false
    private var lastVerifiedOrigin: String?
    private var lastVerifiedAt: Date?
    private var lastPersistedSession: UserSession?
    private var lastPersistedOrigin: String?
    private var lastPersistedProvider: OAuthProvider?
    private var inFlightSessionVerification: (origin: String, task: Task<UserSession, Error>)?

    nonisolated static let defaultSessionVerificationTTL: TimeInterval = 5 * 60

    private let cachedUserKey = "recappi.cachedUserSession"
    private let backendOriginKey = "recappi.backendOrigin"
    private let lastVerifiedKey = "recappi.lastVerifiedAt"
    private let lastProviderKey = "recappi.lastOAuthProvider"

    private init() {
        let initialToken: String?
        if uiTestMode.isEnabled {
            initialToken = nil
        } else if Self.prefersDevelopmentFileStore {
            initialToken = developmentStore.readBearerToken()
        } else {
            initialToken = keychain.readBearerToken()
        }
        cachedBearerToken = initialToken
        hasLoadedBearerTokenCache = !uiTestMode.isEnabled
        let hasPersistedToken = initialToken != nil
        lastPersistedOrigin = defaults.string(forKey: backendOriginKey)
        lastPersistedProvider = defaults.string(forKey: lastProviderKey).flatMap(OAuthProvider.init(rawValue:))

        if let data = defaults.data(forKey: cachedUserKey),
           let session = try? JSONDecoder().decode(UserSession.self, from: data),
           hasPersistedToken {
            lastPersistedSession = session
            authStatus = .signedIn(session)
            authStatusDetail = nil
            authFlowPhase = nil
            SentryReporter.setUserIdentity(session)
        } else {
            authStatus = .signedOut
            authStatusDetail = nil
            authFlowPhase = nil
            SentryReporter.clearUserIdentity()
        }
        DiagnosticsLog.event(
            "auth",
            "store.init status=\(Self.statusLabel(authStatus)) persistedToken=\(hasPersistedToken) uiTest=\(uiTestMode.isEnabled)"
        )
    }

    var currentSession: UserSession? {
        if case .signedIn(let session) = authStatus { return session }
        return nil
    }

    var backendOrigin: String? {
        defaults.string(forKey: backendOriginKey)
    }

    var lastOAuthProvider: OAuthProvider? {
        defaults.string(forKey: lastProviderKey).flatMap(OAuthProvider.init(rawValue:))
    }

    var isAuthBusy: Bool {
        authFlowPhase != nil || authStatus == .authenticating
    }

    func bootstrapForUITestsIfNeeded() async {
        guard uiTestMode.isEnabled else { return }

        let origin = AppConfig.shared.effectiveBackendBaseURL
        let hasInjectedAuth = uiTestMode.authToken != nil

        if hasInjectedAuth {
            _ = deletePersistedBearerToken()
            defaults.removeObject(forKey: cachedUserKey)
            defaults.removeObject(forKey: lastVerifiedKey)
            authStatus = .signedOut
            authStatusDetail = nil
            authFlowPhase = nil
        }

        if let authToken = uiTestMode.authToken,
           let normalized = Self.normalizeBearerToken(authToken) {
            _ = savePersistedBearerToken(normalized)
        }

        guard readPersistedBearerToken() != nil else { return }

        do {
            _ = try await ensureAuthorized(origin: origin)
        } catch {
            // Keep the seeded credential around so UI tests can intentionally
            // cover invalid / expired token states without surprise mutation.
            DiagnosticsLog.warning(
                "auth",
                "startup.ensure_failed originHash=\(Self.normalizeOrigin(origin).hashValue) \(DiagnosticsLog.errorSummary(error))"
            )
        }
    }

    func startOAuth(provider: OAuthProvider, origin: String) async throws -> UserSession {
        DiagnosticsLog.event("auth", "oauth.start provider=\(provider.rawValue) originHash=\(Self.normalizeOrigin(origin).hashValue)")
        beginAuthentication(.starting(provider: provider))
        let resolvedOrigin = Self.normalizeOrigin(origin)
        do {
            let bootstrap = try await NativeOAuthCoordinator().authenticate(
                provider: provider,
                origin: resolvedOrigin
            ) { phase in
                self.authFlowPhase = phase
            }
            persist(
                bearerToken: bootstrap.bearerToken,
                session: bootstrap.session,
                origin: resolvedOrigin,
                provider: provider
            )
            lastVerifiedOrigin = resolvedOrigin
            lastVerifiedAt = Date()
            setAuthState(.signedIn(bootstrap.session), detail: nil, phase: nil)
            SentryReporter.setUserIdentity(bootstrap.session)
            DiagnosticsLog.event(
                "auth",
                "oauth.succeeded provider=\(provider.rawValue) userHash=\(bootstrap.session.userId.hashValue) originHash=\(resolvedOrigin.hashValue)"
            )
            return bootstrap.session
        } catch {
            if let apiError = error as? RecappiAPIError, apiError == .unauthorized {
                authStatus = .expired
            } else {
                authStatus = .failed
            }
            authStatusDetail = NetworkErrorPresenter.userFacingMessage(for: error)
            authFlowPhase = nil
            DiagnosticsLog.error(
                "auth",
                "oauth.failed provider=\(provider.rawValue) \(DiagnosticsLog.errorSummary(error))"
            )
            throw error
        }
    }

    func importBearerToken(_ raw: String, origin: String) async throws -> UserSession {
        let cleaned = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let normalized = Self.normalizeBearerToken(cleaned) else {
            authStatus = .failed
            authStatusDetail = RecappiSessionError.invalidBearerFormat.localizedDescription
            authFlowPhase = nil
            DiagnosticsLog.warning("auth", "token_import.invalid_format")
            throw RecappiSessionError.invalidBearerFormat
        }

        beginAuthentication(.verifyingSession(provider: nil))
        let resolvedOrigin = Self.normalizeOrigin(origin)
        DiagnosticsLog.event("auth", "token_import.verify.start originHash=\(resolvedOrigin.hashValue)")
        let client = RecappiAPIClient(origin: resolvedOrigin, bearerToken: normalized)

        do {
            let lookup = try await client.getSession()
            guard let session = lookup.userSession else {
                discardPersistedCredentialStorage()
                authStatus = .failed
                DiagnosticsLog.warning("auth", "token_import.invalid_session originHash=\(resolvedOrigin.hashValue)")
                throw RecappiSessionError.invalidSession
            }

            persist(
                bearerToken: lookup.bearerToken ?? normalized,
                session: session,
                origin: resolvedOrigin,
                provider: lastOAuthProvider
            )
            lastVerifiedOrigin = resolvedOrigin
            lastVerifiedAt = Date()
            setAuthState(.signedIn(session), detail: nil, phase: nil)
            SentryReporter.setUserIdentity(session)
            DiagnosticsLog.event(
                "auth",
                "token_import.succeeded userHash=\(session.userId.hashValue) originHash=\(resolvedOrigin.hashValue)"
            )
            return session
        } catch let error as RecappiAPIError where error == .unauthorized {
            authStatus = .expired
            authStatusDetail = NetworkErrorPresenter.userFacingMessage(for: error)
            authFlowPhase = nil
            DiagnosticsLog.warning(
                "auth",
                "token_import.unauthorized originHash=\(resolvedOrigin.hashValue) \(DiagnosticsLog.errorSummary(error))"
            )
            throw error
        } catch {
            authStatus = .failed
            authStatusDetail = NetworkErrorPresenter.userFacingMessage(for: error)
            authFlowPhase = nil
            DiagnosticsLog.error(
                "auth",
                "token_import.failed originHash=\(resolvedOrigin.hashValue) \(DiagnosticsLog.errorSummary(error))"
            )
            throw error
        }
    }

    func reconnect(origin: String) async throws -> UserSession {
        let provider = lastOAuthProvider ?? .google
        return try await startOAuth(provider: provider, origin: origin)
    }

    func ensureAuthorized(origin: String, forceRefresh: Bool = false) async throws -> UserSession {
        guard let bearerToken = readPersistedBearerToken() else {
            resetVerificationCache()
            setAuthState(.signedOut, detail: nil, phase: nil)
            SentryReporter.clearUserIdentity()
            DiagnosticsLog.warning("auth", "ensure.no_token")
            throw RecappiSessionError.notSignedIn
        }

        let resolvedOrigin = Self.normalizeOrigin(origin)
        if let session = currentSession,
           Self.shouldReuseVerifiedSession(
               currentSession: session,
               hasBearerToken: true,
               verifiedOrigin: lastVerifiedOrigin,
               requestedOrigin: resolvedOrigin,
               verifiedAt: lastVerifiedAt,
               now: Date(),
               ttl: Self.defaultSessionVerificationTTL,
               forceRefresh: forceRefresh
           ) {
            return session
        }

        if !forceRefresh,
           let inFlight = inFlightSessionVerification,
           inFlight.origin == resolvedOrigin {
            return try await inFlight.task.value
        }

        let task = Task<UserSession, Error> { @MainActor [self] in
            DiagnosticsLog.event("auth", "ensure.start originHash=\(resolvedOrigin.hashValue)")
            let client = RecappiAPIClient(origin: resolvedOrigin, bearerToken: bearerToken)

            do {
                let lookup = try await client.getSession()
                guard let session = lookup.userSession else {
                    DiagnosticsLog.warning("auth", "ensure.nil_user_session originHash=\(resolvedOrigin.hashValue)")
                    discardPersistedCredentialStorage()
                    setAuthState(
                        .expired,
                        detail: NetworkErrorPresenter.userFacingMessage(for: RecappiAPIError.unauthorized),
                        phase: nil
                    )
                    SentryReporter.clearUserIdentity()
                    throw RecappiSessionError.invalidSession
                }

                persist(
                    bearerToken: lookup.bearerToken ?? bearerToken,
                    session: session,
                    origin: resolvedOrigin,
                    provider: lastOAuthProvider
                )
                lastVerifiedOrigin = resolvedOrigin
                lastVerifiedAt = Date()
                setAuthState(.signedIn(session), detail: nil, phase: nil)
                SentryReporter.setUserIdentity(session)
                DiagnosticsLog.event(
                    "auth",
                    "ensure.succeeded userHash=\(session.userId.hashValue) originHash=\(resolvedOrigin.hashValue)"
                )
                return session
            } catch let error as RecappiAPIError where error == .unauthorized {
                resetVerificationCache()
                setAuthState(
                    .expired,
                    detail: NetworkErrorPresenter.userFacingMessage(for: error),
                    phase: nil
                )
                SentryReporter.clearUserIdentity()
                DiagnosticsLog.warning(
                    "auth",
                    "ensure.unauthorized originHash=\(resolvedOrigin.hashValue) \(DiagnosticsLog.errorSummary(error))"
                )
                throw error
            } catch {
                let detail = NetworkErrorPresenter.userFacingMessage(for: error)
                if authStatusDetail != detail {
                    authStatusDetail = detail
                }
                if authFlowPhase != nil {
                    authFlowPhase = nil
                }
                DiagnosticsLog.warning(
                    "auth",
                    "ensure.transient_error originHash=\(resolvedOrigin.hashValue) statusUnchanged=\(Self.statusLabel(authStatus)) \(DiagnosticsLog.errorSummary(error))"
                )
                throw error
            }
        }

        inFlightSessionVerification = (origin: resolvedOrigin, task: task)
        defer {
            if inFlightSessionVerification?.origin == resolvedOrigin {
                inFlightSessionVerification = nil
            }
        }
        return try await task.value
    }

    nonisolated static func shouldReuseVerifiedSession(
        currentSession: UserSession?,
        hasBearerToken: Bool,
        verifiedOrigin: String?,
        requestedOrigin: String,
        verifiedAt: Date?,
        now: Date,
        ttl: TimeInterval = defaultSessionVerificationTTL,
        forceRefresh: Bool = false
    ) -> Bool {
        guard !forceRefresh,
              currentSession != nil,
              hasBearerToken,
              let verifiedOrigin,
              verifiedOrigin == normalizeOrigin(requestedOrigin),
              let verifiedAt else {
            return false
        }
        let elapsed = now.timeIntervalSince(verifiedAt)
        return elapsed >= 0 && elapsed < ttl
    }

    func handleUnauthorized(origin: String) async throws -> UserSession {
        DiagnosticsLog.warning("auth", "handle_unauthorized originHash=\(Self.normalizeOrigin(origin).hashValue)")
        resetVerificationCache()
        setAuthState(
            .expired,
            detail: NetworkErrorPresenter.userFacingMessage(for: RecappiAPIError.unauthorized),
            phase: nil
        )
        _ = deletePersistedBearerToken()
        defaults.removeObject(forKey: cachedUserKey)
        defaults.removeObject(forKey: lastVerifiedKey)
        lastPersistedSession = nil
        SentryReporter.clearUserIdentity()

        if uiTestMode.isEnabled {
            throw RecappiSessionError.reauthenticationUnavailableInUITests
        }

        return try await reconnect(origin: origin)
    }

    func bearerToken() -> String? {
        readPersistedBearerToken()
    }

    func signOut(origin: String) async {
        let resolvedOrigin = Self.normalizeOrigin(origin)
        DiagnosticsLog.event("auth", "sign_out.start originHash=\(resolvedOrigin.hashValue)")
        authFlowPhase = .signingOut
        authStatusDetail = nil

        if let bearerToken = readPersistedBearerToken() {
            let client = RecappiAPIClient(origin: resolvedOrigin, bearerToken: bearerToken)
            do {
                try await client.signOut()
            } catch let error as RecappiAPIError where error == .unauthorized {
                // Treat an already-expired token as signed out and continue clearing local state.
                DiagnosticsLog.warning("auth", "sign_out.remote_already_unauthorized")
            } catch {
                // Remote revocation is best-effort; local sign-out still wins.
                DiagnosticsLog.warning("auth", "sign_out.remote_revoke_failed \(DiagnosticsLog.errorSummary(error))")
            }
        }

        clearSession()
        DiagnosticsLog.event("auth", "sign_out.local_cleared")
    }

    func clearSession() {
        discardPersistedCredentialStorage()
        defaults.removeObject(forKey: backendOriginKey)
        lastPersistedOrigin = nil
        setAuthState(.signedOut, detail: nil, phase: nil)
        SentryReporter.clearUserIdentity()
    }

    private func discardPersistedCredentialStorage() {
        resetVerificationCache()
        _ = deletePersistedBearerToken()
        defaults.removeObject(forKey: cachedUserKey)
        defaults.removeObject(forKey: lastVerifiedKey)
        lastPersistedSession = nil
    }

    private func resetVerificationCache() {
        lastVerifiedOrigin = nil
        lastVerifiedAt = nil
        inFlightSessionVerification = nil
    }

    private func setAuthState(_ status: AuthStatus, detail: String?, phase: AuthFlowPhase?) {
        if authStatus != status {
            authStatus = status
        }
        if authStatusDetail != detail {
            authStatusDetail = detail
        }
        if authFlowPhase != phase {
            authFlowPhase = phase
        }
    }

    private func beginAuthentication(_ phase: AuthFlowPhase) {
        setAuthState(.authenticating, detail: nil, phase: phase)
    }

    private func persist(
        bearerToken: String,
        session: UserSession,
        origin: String,
        provider: OAuthProvider?
    ) {
        _ = savePersistedBearerToken(bearerToken)
        if lastPersistedOrigin != origin {
            defaults.set(origin, forKey: backendOriginKey)
            lastPersistedOrigin = origin
        }
        defaults.set(Date().timeIntervalSince1970, forKey: lastVerifiedKey)
        if let provider, lastPersistedProvider != provider {
            defaults.set(provider.rawValue, forKey: lastProviderKey)
            lastPersistedProvider = provider
        }
        if lastPersistedSession != session,
           let data = try? JSONEncoder().encode(session) {
            defaults.set(data, forKey: cachedUserKey)
            lastPersistedSession = session
        }
    }

    private static func statusLabel(_ status: AuthStatus) -> String {
        switch status {
        case .signedOut:
            return "signedOut"
        case .authenticating:
            return "authenticating"
        case .signedIn:
            return "signedIn"
        case .expired:
            return "expired"
        case .failed:
            return "failed"
        }
    }

    private func readPersistedBearerToken() -> String? {
        if uiTestMode.isEnabled {
            return uiTestBearerToken
        }
        if hasLoadedBearerTokenCache {
            return cachedBearerToken
        }
        let token = Self.prefersDevelopmentFileStore
            ? developmentStore.readBearerToken()
            : keychain.readBearerToken()
        cachedBearerToken = token
        hasLoadedBearerTokenCache = true
        return token
    }

    private func savePersistedBearerToken(_ value: String) -> Bool {
        if uiTestMode.isEnabled {
            uiTestBearerToken = value
            return true
        }
        if hasLoadedBearerTokenCache, cachedBearerToken == value {
            return true
        }
        let saved = Self.prefersDevelopmentFileStore
            ? developmentStore.saveBearerToken(value)
            : keychain.saveBearerToken(value)
        if saved {
            cachedBearerToken = value
            hasLoadedBearerTokenCache = true
        }
        return saved
    }

    private func deletePersistedBearerToken() -> Bool {
        if uiTestMode.isEnabled {
            let hadValue = uiTestBearerToken != nil
            uiTestBearerToken = nil
            return hadValue
        }
        cachedBearerToken = nil
        hasLoadedBearerTokenCache = true
        if Self.prefersDevelopmentFileStore {
            return developmentStore.deleteBearerToken()
        }
        return keychain.deleteBearerToken()
    }

    private static var prefersDevelopmentFileStore: Bool {
        #if DEBUG
        return ProcessInfo.processInfo.environment["RECAPPI_USE_KEYCHAIN_AUTH"] != "1"
        #else
        return ProcessInfo.processInfo.environment["RECAPPI_USE_FILE_AUTH_STORAGE"] == "1"
        #endif
    }

    nonisolated static func normalizeOrigin(_ raw: String) -> String {
        raw.trimmingCharacters(in: CharacterSet(charactersIn: "/ "))
    }

    /// The current account partition (userId + normalized backend origin) used to
    /// scope local recording sessions. nil when signed out. Matches
    /// CloudLibraryStore.cacheContext() so app + CLI partition identically.
    static func currentLocalSessionAccount() -> (userId: String, backendOrigin: String)? {
        guard let userId = shared.currentSession?.userId, !userId.isEmpty else { return nil }
        return (userId, normalizeOrigin(AppConfig.shared.effectiveBackendBaseURL))
    }

    nonisolated static func normalizeBearerToken(_ raw: String) -> String? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }

        if trimmed.lowercased().hasPrefix("bearer ") {
            let suffix = trimmed.dropFirst("Bearer ".count)
            let value = suffix.trimmingCharacters(in: .whitespacesAndNewlines)
            return value.isEmpty ? nil : value
        }

        if trimmed.lowercased().hasPrefix("set-auth-token:") {
            let suffix = trimmed.dropFirst("set-auth-token:".count)
            let value = suffix.trimmingCharacters(in: .whitespacesAndNewlines)
            return value.isEmpty ? nil : value
        }

        return trimmed
    }

}
