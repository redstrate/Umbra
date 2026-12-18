// SPDX-FileCopyrightText: 2023 Joshua Goins <josh@redstrate.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "launchercore.h"

#ifdef Q_OS_LINUX
#include <KFileMetaData/UserMetaData>
#endif
#include <KLocalizedString>
#include <KSystemInhibitor>
#include <QDir>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QStandardPaths>
#include <qcoronetworkreply.h>

#include "account.h"
#include "accountconfig.h"
#include "gamerunner.h"
#include "profileconfig.h"
#include "squareenixlogin.h"
#include "umbra_log.h"
#include "utility.h"

using namespace Qt::StringLiterals;

LauncherCore::LauncherCore()
    : QObject()
{
    m_config = new Config(KSharedConfig::openConfig(QStringLiteral("umbrarc"), KConfig::SimpleConfig, QStandardPaths::AppConfigLocation), this);
    if (config()->verboseLogging()) {
        QLoggingCategory::setFilterRules(QStringLiteral("zone.xiv.umbra*=true"));
    }

    m_mgr = new QNetworkAccessManager(this);
    m_squareEnixLogin = new SquareEnixLogin(*this, this);
    m_profileManager = new ProfileManager(this);
    m_accountManager = new AccountManager(this, this);
    m_runner = new GameRunner(*this, this);

    connect(this, &LauncherCore::gameClosed, this, &LauncherCore::handleGameExit);

    m_profileManager->load();
    m_accountManager->load();

    // restore profile -> account connections
    for (const auto profile : m_profileManager->profiles()) {
        if (const auto account = m_accountManager->getByUuid(profile->config()->account())) {
            profile->setAccount(account);
        }
    }

    // set default profile, if found
    if (const auto profile = m_profileManager->getProfileByUUID(currentProfileId())) {
        setCurrentProfile(profile);
    }

    m_loadingFinished = true;
    Q_EMIT loadingFinished();
}

LauncherCore::~LauncherCore()
{
    m_config->save();
}

void LauncherCore::login(Profile *profile, const QString &username, const QString &password)
{
    Q_ASSERT(profile != nullptr);

    inhibitSleep();

    const auto loginInformation = new LoginInformation(this);
    loginInformation->profile = profile;

    loginInformation->username = username;
    loginInformation->password = password;

    if (profile->account()->config()->rememberPassword()) {
        profile->account()->setPassword(password);
    }

    beginLogin(*loginInformation);
}

bool LauncherCore::autoLogin(Profile *profile)
{
    Q_ASSERT(profile != nullptr);

    login(profile, profile->account()->config()->name(), profile->account()->getPassword());
    return true;
}

void LauncherCore::immediatelyLaunch(Profile *profile)
{
    Q_ASSERT(profile != nullptr);

    m_runner->beginGameExecutable(*profile, std::nullopt);
}

Profile *LauncherCore::currentProfile() const
{
    return m_profileManager->getProfile(m_currentProfileIndex);
}

void LauncherCore::setCurrentProfile(const Profile *profile)
{
    Q_ASSERT(profile != nullptr);

    const int newIndex = m_profileManager->getProfileIndex(profile->uuid());
    if (newIndex != m_currentProfileIndex) {
        m_currentProfileIndex = newIndex;

        auto stateConfig = KSharedConfig::openStateConfig();
        stateConfig->group(QStringLiteral("General")).writeEntry(QStringLiteral("CurrentProfile"), profile->uuid());
        stateConfig->sync();

        Q_EMIT currentProfileChanged();
    }
}

[[nodiscard]] QString LauncherCore::autoLoginProfileName() const
{
    return config()->autoLoginProfile();
}

[[nodiscard]] Profile *LauncherCore::autoLoginProfile() const
{
    if (config()->autoLoginProfile().isEmpty()) {
        return nullptr;
    }
    return m_profileManager->getProfileByUUID(config()->autoLoginProfile());
}

void LauncherCore::setAutoLoginProfile(const Profile *profile)
{
    if (profile != nullptr) {
        auto uuid = profile->uuid();
        if (uuid != config()->autoLoginProfile()) {
            config()->setAutoLoginProfile(uuid);
        }
    } else {
        config()->setAutoLoginProfile({});
    }

    config()->save();
    Q_EMIT autoLoginProfileChanged();
}

void LauncherCore::buildRequest(QNetworkRequest &request)
{
    Utility::setSSL(request);

    const auto hashString = QSysInfo::bootUniqueId();

    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(hashString);

    QByteArray bytes = hash.result();
    bytes.resize(4);

    auto checkSum = (uint8_t)-(bytes[0] + bytes[1] + bytes[2] + bytes[3]);
    bytes.prepend(checkSum);

    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("SQEXAuthor/2.0.0(Windows 6.2; ja-jp; %1)").arg(QString::fromUtf8(bytes.toHex())));

    request.setRawHeader(QByteArrayLiteral("Accept"),
                         QByteArrayLiteral("image/gif, image/jpeg, image/pjpeg, application/x-ms-application, application/xaml+xml, "
                                           "application/x-ms-xbap, */*"));
    request.setRawHeader(QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("gzip, deflate"));
    request.setRawHeader(QByteArrayLiteral("Accept-Language"), QByteArrayLiteral("en-us"));
    request.setRawHeader(QByteArrayLiteral("Connection"), QByteArrayLiteral("Keep-Alive"));
    request.setRawHeader(QByteArrayLiteral("Cookie"), QByteArrayLiteral("_rsid=\"\""));
    request.setTransferTimeout();
}

void LauncherCore::setupIgnoreSSL(QNetworkReply *reply)
{
    Q_ASSERT(reply != nullptr);

    if (reply->request().url().scheme() == QStringLiteral("http")) {
        connect(reply, &QNetworkReply::sslErrors, this, [reply](const QList<QSslError> &errors) {
            reply->ignoreSslErrors(errors);
        });
    }
}

bool LauncherCore::isLoadingFinished() const
{
    return m_loadingFinished;
}

bool LauncherCore::needsCompatibilityTool()
{
#ifdef Q_OS_WINDOWS
    return false;
#endif
    return true;
}

bool LauncherCore::isPatching() const
{
    return m_isPatching;
}

QNetworkAccessManager *LauncherCore::mgr()
{
    return m_mgr;
}

Config *LauncherCore::config() const
{
    return m_config;
}

ProfileManager *LauncherCore::profileManager()
{
    return m_profileManager;
}

AccountManager *LauncherCore::accountManager()
{
    return m_accountManager;
}

QCoro::Task<> LauncherCore::beginLogin(LoginInformation &info)
{
    const std::optional<LoginAuth> auth = co_await m_squareEnixLogin->login(&info);

    // If we expect an auth ticket, don't continue if missing
    if (auth == std::nullopt) {
        co_return;
    }

    Q_EMIT stageChanged(i18n("Launching game..."));

    m_runner->beginGameExecutable(*info.profile, auth);
}

QCoro::Task<> LauncherCore::handleGameExit()
{
    qCDebug(UMBRA_LOG) << "Game has closed.";

    uninhibitSleep();

    // Otherwise, quit when everything is finished.
    if (config()->closeWhenLaunched()) {
        QCoreApplication::exit();
    }

    co_return;
}

QCoro::Task<> LauncherCore::beginAutoConfiguration(Account *account, QString url)
{
    // NOTE: url is intentionally copied so it doesn't deference during coroutine execution

    QUrl requestUrl = QUrl::fromUserInput(url);
    requestUrl.setPath(QStringLiteral("/.well-known/legacyxiv"));

    QNetworkRequest request(requestUrl);
    request.setTransferTimeout();
    Utility::printRequest(QStringLiteral("GET"), request);

    auto reply = m_mgr->get(request);
    co_await reply;

    if (reply->error() != QNetworkReply::NoError) {
        qWarning(UMBRA_LOG) << "Failed to fetch configuration from" << url << reply->errorString();
        Q_EMIT account->autoConfigurationResult(i18n("Configuration Error"), i18n("Failed to fetch configuration from %1:\n\n%2", url, reply->errorString()));
        reply->deleteLater();
        co_return;
    }

    const QJsonDocument document = QJsonDocument::fromJson(reply->readAll());
    const QJsonObject obj = document.object();
    reply->deleteLater();

    account->config()->setGamePatchServer(obj["game_patch_server"_L1].toString());
    account->config()->setBootPatchServer(obj["boot_patch_server"_L1].toString());
    account->config()->setLobbyServer(obj["lobby_server"_L1].toString());
    account->config()->setLoginServer(obj["login_server"_L1].toString());

    Q_EMIT account->autoConfigurationResult(i18n("Configuration Successful"), i18n("Configuration from %1 applied! You can now log into this server.", url));

    co_return;
}

QCoro::Task<> LauncherCore::beginCheckIfServerIsValid(QString url)
{
    // NOTE: url is intentionally copied so it doesn't deference during coroutine execution

    QUrl requestUrl = QUrl::fromUserInput(url);
    requestUrl.setPath(QStringLiteral("/.well-known/legacyxiv"));

    QNetworkRequest request(requestUrl);
    request.setTransferTimeout();
    Utility::printRequest(QStringLiteral("GET"), request);

    auto reply = m_mgr->get(request);
    co_await reply;

    if (reply->error() != QNetworkReply::NoError) {
        Q_EMIT serverCheckResult(false, i18n("Configuration Error"), i18n("Failed to fetch configuration from %1:\n\n%2", url, reply->errorString()));
        reply->deleteLater();
        co_return;
    }
    reply->deleteLater();

    Q_EMIT serverCheckResult(true, {}, {});
    co_return;
}

void LauncherCore::inhibitSleep()
{
    uninhibitSleep(); // clean up the previous one (if any)
    m_inhibitor = new KSystemInhibitor(i18n("Playing a game"), KSystemInhibitor::Type::Suspend, nullptr, this);
}

void LauncherCore::uninhibitSleep()
{
    delete m_inhibitor;
    m_inhibitor = nullptr;
}

QString LauncherCore::currentProfileId() const
{
    return KSharedConfig::openStateConfig()->group(QStringLiteral("General")).readEntry(QStringLiteral("CurrentProfile"));
}

void LauncherCore::openOfficialLauncher(Profile *profile)
{
    Q_ASSERT(profile != nullptr);
    m_runner->openOfficialLauncher(*profile);
}

void LauncherCore::openConfigTool(Profile *profile)
{
    Q_ASSERT(profile != nullptr);
    m_runner->openConfigTool(*profile);
}

void LauncherCore::downloadServerConfiguration(Account *account, const QString &url)
{
    beginAutoConfiguration(account, url);
}

void LauncherCore::checkIfServerIsValid(const QString &url)
{
    beginCheckIfServerIsValid(url);
}

void LauncherCore::resetServerConfiguration(Account *account)
{
    account->config()->setGamePatchServer({});
    account->config()->setBootPatchServer({});
    account->config()->setLobbyServer({});
    account->config()->setLoginServer({});

    Q_EMIT account->resetConfiguration();
}

QString LauncherCore::readHostPath(const QString &path)
{
#ifdef Q_OS_LINUX
    KFileMetaData::UserMetaData metadata(path);
    if (metadata.hasAttribute(QStringLiteral("document-portal.host-path"))) {
        return metadata.attribute(QStringLiteral("document-portal.host-path"));
    }
#endif

    return path;
}

#include "moc_launchercore.cpp"
