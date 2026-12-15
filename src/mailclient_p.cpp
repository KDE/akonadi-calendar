/*
  SPDX-FileCopyrightText: 1998 Barry D Benowitz <b.benowitz@telesciences.com>
  SPDX-FileCopyrightText: 2001 Cornelius Schumacher <schumacher@kde.org>
  SPDX-FileCopyrightText: 2009 Allen Winter <winter@kde.org>

  SPDX-License-Identifier: LGPL-2.0-or-later
*/
// clazy:excludeall=lambda-in-connect

#include "mailclient_p.h"

#include "akonadi-calendar-version.h"
#include "akonadicalendar_debug.h"
#include "mailbodyformatter_p.h"

#include <Akonadi/Collection>

#include <KCalendarCore/Attendee>
#include <KCalendarCore/Incidence>
#include <KEmailAddress>
#include <KIdentityManagementCore/Identity>

#include <Akonadi/MessageQueueJob>
#include <MailTransport/Transport>
#include <MailTransport/TransportManager>

#include <KMime/Content>
#include <KMime/Headers>
#include <KMime/Message>

#include <QGpgME/EncryptJob>
#include <QGpgME/Protocol>
#include <QGpgME/SignEncryptJob>
#include <QGpgME/SignJob>
#include <gpgme++/encryptionresult.h>
#include <gpgme++/signingresult.h>

#include <Libkleo/Enum>
#include <Libkleo/ExpiryChecker>
#include <Libkleo/ExpiryCheckerConfig>
#include <Libkleo/ExpiryCheckerSettings>
#include <Libkleo/Formatting>
#include <Libkleo/KeyResolver>

#include <KConfigGroup>
#include <KGuiItem>
#include <KJob>
#include <KLocalizedString>
#include <KMessageBox>
#include <KSharedConfig>
#include <KStandardGuiItem>

#include <QDateTime>

using namespace Qt::Literals::StringLiterals;
using namespace Akonadi;

static QStringList extractEmailAndNormalize(const QString &email)
{
    const QStringList splittedEmail = KEmailAddress::splitAddressList(email);
    QStringList normalizedEmail;
    normalizedEmail.reserve(splittedEmail.count());
    for (const QString &emailItem : splittedEmail) {
        const QString str = KEmailAddress::extractEmailAddress(KEmailAddress::normalizeAddressesAndEncodeIdn(emailItem));
        normalizedEmail << str;
    }
    return normalizedEmail;
}

void MailClient::queueMessage(const MailTransport::Transport *transport,
                              const KCalendarCore::IncidenceBase::Ptr &incidence,
                              const KIdentityManagementCore::Identity &identity,
                              const MessageData &msg,
                              const std::shared_ptr<KMime::Message> &message)
{
    Akonadi::MessageQueueJob *qjob = mFactory->createMessageQueueJob(incidence, identity, this);
    qjob->setMessage(message);

    if (identity.disabledFcc()) {
        qjob->sentBehaviourAttribute().setSentBehaviour(Akonadi::SentBehaviourAttribute::Delete);
    } else {
        const Akonadi::Collection sentCollection(identity.fcc().toLongLong());
        if (sentCollection.isValid()) {
            qjob->sentBehaviourAttribute().setSentBehaviour(Akonadi::SentBehaviourAttribute::MoveToCollection);
            qjob->sentBehaviourAttribute().setMoveToCollection(sentCollection);
        } else {
            qjob->sentBehaviourAttribute().setSentBehaviour(Akonadi::SentBehaviourAttribute::MoveToDefaultSentCollection);
        }
    }

    if (transport) {
        qjob->transportAttribute().setTransportId(transport->id());
    }

    if (transport && transport->specifySenderOverwriteAddress()) {
        qjob->addressAttribute().setFrom(
            KEmailAddress::extractEmailAddress(KEmailAddress::normalizeAddressesAndEncodeIdn(transport->senderOverwriteAddress())));
    } else {
        qjob->addressAttribute().setFrom(KEmailAddress::extractEmailAddress(KEmailAddress::normalizeAddressesAndEncodeIdn(msg.from)));
    }

    qjob->addressAttribute().setTo(extractEmailAndNormalize(msg.to.join(u", "_s)));
    qjob->addressAttribute().setCc(extractEmailAndNormalize(msg.cc.join(u", "_s)));
    if (msg.bccMe) {
        qjob->addressAttribute().setBcc(extractEmailAndNormalize(msg.from));
    }

    message->assemble();
    connect(qjob, &KJob::finished, this, &MailClient::handleQueueJobFinished);
    qjob->start();
}

MailClient::MailClient(ITIPHandlerComponentFactory *factory, QObject *parent)
    : QObject(parent)
    , mFactory(factory ? factory : new ITIPHandlerComponentFactory(this))
{
}

MailClient::~MailClient() = default;

void MailClient::mailAttendees(const KCalendarCore::IncidenceBase::Ptr &incidence,
                               const KIdentityManagementCore::Identity &identity,
                               KCalendarCore::iTIPMethod method,
                               bool bccMe,
                               const QString &attachment,
                               const QString &mailTransport,
                               MailPrivacyFlags mailPrivacy)
{
    Q_ASSERT(incidence);
    KCalendarCore::Attendee::List const attendees = incidence->attendees();
    if (attendees.isEmpty()) {
        qCWarning(AKONADICALENDAR_LOG) << "There are no attendees to e-mail";
        Q_EMIT finished(ResultNoAttendees, i18n("There are no attendees to e-mail"));
        return;
    }

    MessageData msg;
    msg.bccMe = bccMe;
    msg.attachment = attachment;
    msg.from = incidence->organizer().fullName();
    msg.method = KCalendarCore::ScheduleMessage::methodName(method);

    const QString organizerEmail = incidence->organizer().email();

    const int numberOfAttendees = attendees.count();
    for (int i = 0; i < numberOfAttendees; ++i) {
        const KCalendarCore::Attendee &a = attendees.at(i);

        const QString email = a.email();
        if (email.isEmpty()) {
            continue;
        }

        // In case we (as one of our identities) are the organizer we are sending
        // this mail. We could also have added ourselves as an attendee, in which
        // case we don't want to send ourselves a notification mail.
        if (organizerEmail == email) {
            continue;
        }

        // Optional Participants and Non-Participants are copied on the email
        if (a.role() == KCalendarCore::Attendee::OptParticipant || a.role() == KCalendarCore::Attendee::NonParticipant) {
            msg.cc.push_back(email);
        } else {
            msg.to.push_back(email);
        }
    }
    if (msg.cc.isEmpty() && msg.to.isEmpty()) {
        // Not really to be called a groupware meeting, eh
        qCWarning(AKONADICALENDAR_LOG) << "There are really no attendees to e-mail";
        Q_EMIT finished(ResultReallyNoAttendees, i18n("There are no attendees to e-mail"));
        return;
    }

    if (incidence->type() != KCalendarCore::Incidence::TypeFreeBusy) {
        KCalendarCore::Incidence::Ptr const inc = incidence.staticCast<KCalendarCore::Incidence>();
        msg.subject = inc->summary();
    } else {
        msg.subject = i18n("Free Busy Object");
    }

    msg.body = MailBodyFormatter::mailBodyStr(incidence);
    msg.sign = (mailPrivacy & MailPrivacySign) == MailPrivacySign;
    msg.encrypt = (mailPrivacy & MailPrivacyEncrypt) == MailPrivacyEncrypt;

    send(incidence, identity, msg, mailTransport);
}

void MailClient::mailOrganizer(const KCalendarCore::IncidenceBase::Ptr &incidence,
                               const KIdentityManagementCore::Identity &identity,
                               const QString &from,
                               KCalendarCore::iTIPMethod method,
                               bool bccMe,
                               const QString &attachment,
                               const QString &sub,
                               const QString &mailTransport,
                               MailPrivacyFlags mailPrivacy)
{
    MessageData msg;
    msg.from = from;
    msg.to.push_back(incidence->organizer().fullName());
    msg.bccMe = bccMe;
    msg.subject = sub;
    msg.attachment = attachment;
    msg.method = KCalendarCore::ScheduleMessage::methodName(method);

    if (incidence->type() != KCalendarCore::Incidence::TypeFreeBusy) {
        KCalendarCore::Incidence::Ptr const inc = incidence.staticCast<KCalendarCore::Incidence>();
        if (msg.subject.isEmpty()) {
            msg.subject = inc->summary();
        }
    } else {
        msg.subject = i18n("Free Busy Message");
    }

    msg.body = MailBodyFormatter::mailBodyStr(incidence);
    msg.sign = (mailPrivacy & MailPrivacySign) == MailPrivacySign;
    msg.encrypt = (mailPrivacy & MailPrivacyEncrypt) == MailPrivacyEncrypt;

    send(incidence, identity, msg, mailTransport);
}

void MailClient::mailTo(const KCalendarCore::IncidenceBase::Ptr &incidence,
                        const KIdentityManagementCore::Identity &identity,
                        const QString &from,
                        KCalendarCore::iTIPMethod method,
                        bool bccMe,
                        const QString &recipients,
                        const QString &attachment,
                        const QString &mailTransport,
                        MailPrivacyFlags mailPrivacy)
{
    MessageData msg;
    msg.to = extractEmailAndNormalize(recipients);
    msg.from = from;
    msg.bccMe = bccMe;
    msg.attachment = attachment;
    msg.method = KCalendarCore::ScheduleMessage::methodName(method);

    if (incidence->type() != KCalendarCore::Incidence::TypeFreeBusy) {
        KCalendarCore::Incidence::Ptr const inc = incidence.staticCast<KCalendarCore::Incidence>();
        msg.subject = inc->summary();
    } else {
        msg.subject = i18n("Free Busy Message");
    }

    msg.body = MailBodyFormatter::mailBodyStr(incidence);
    msg.sign = (mailPrivacy & MailPrivacySign) == MailPrivacySign;
    msg.encrypt = (mailPrivacy & MailPrivacyEncrypt) == MailPrivacyEncrypt;

    send(incidence, identity, msg, mailTransport);
}

void MailClient::send(const KCalendarCore::IncidenceBase::Ptr &incidence,
                      const KIdentityManagementCore::Identity &identity,
                      const MessageData &_msg,
                      const QString &mailTransport)
{
    if (!MailTransport::TransportManager::self()->showTransportCreationDialog(nullptr, MailTransport::TransportManager::IfNoTransportExists)) {
        Q_EMIT finished(ResultErrorCreatingTransport, i18n("Error while creating transport"));
        return;
    }

    MessageData msg = _msg;

    // We must have a recipients list for most MUAs. Thus, if the 'to' list
    // is empty simply use the 'from' address as the recipient.
    if (msg.to.isEmpty()) {
        msg.to.push_back(msg.from);
    }
    qCDebug(AKONADICALENDAR_LOG) << "\nFrom:" << msg.from << "\nTo:" << msg.to << "\nCC:" << msg.cc << "\nSubject:" << msg.subject << "\nBody: \n"
                                 << msg.body << "\nAttachment:\n"
                                 << msg.attachment << "\nmailTransport: " << mailTransport << "\nidentity:" << identity.identityName();

    // With no explicit transport, use the transport configured for the
    // sending identity instead of falling back to the default transport.
    QString transportName = mailTransport;
    if (transportName.isEmpty() && !identity.transport().isEmpty()) {
        bool ok = false;
        const int identityTransportId = identity.transport().toInt(&ok);
        if (ok && identityTransportId > 0) {
            if (const auto *identityTransport = MailTransport::TransportManager::self()->transportById(identityTransportId, false)) {
                transportName = identityTransport->name();
            }
        }
    }

    const auto *transport = MailTransport::TransportManager::self()->transportByName(transportName);
    if (!transport) {
        qCritical() << "Error fetching transport; mailTransport" << mailTransport << MailTransport::TransportManager::self()->defaultTransportName();
        Q_EMIT finished(ResultErrorFetchingTransport, i18n("Error fetching transport. Unable to send invitations"));
        return;
    }

    const auto settings = KSharedConfig::openConfig(u"mailcomposerrc"_s);
    const KConfigGroup cryptoSettings(settings, u"Composer"_s);
    const bool sign = msg.sign || identity.pgpAutoSign();
    const bool encrypt = msg.encrypt || identity.pgpAutoEncrypt();
    std::unique_ptr<ITIPHandlerDialogDelegate> dialogDelegate(
        mFactory->createITIPHanderDialogDelegate(qSharedPointerCast<KCalendarCore::Incidence>(incidence), KCalendarCore::iTIPMethod::iTIPNoMethod));
    const bool warnUnsigned = identity.encryptionOverride() ? identity.warnNotSign() : cryptoSettings.readEntry(u"crypto-warning-unsigned"_s, false);
    if (!sign && warnUnsigned
        && dialogDelegate->warningContinueCancel(i18n("This invitation will not be signed."),
                                                 i18nc("@title:window", "Unsigned Invitation"),
                                                 KGuiItem(i18nc("@action:button", "Send &Unsigned")))
            == KMessageBox::Cancel) {
        Q_EMIT finished(ResultCanceled, i18n("Sending the invitation was canceled."));
        return;
    }
    const bool warnUnencrypted = identity.encryptionOverride() ? identity.warnNotEncrypt() : cryptoSettings.readEntry(u"crypto-warning-unencrypted"_s, false);
    if (!encrypt && warnUnencrypted
        && dialogDelegate->warningContinueCancel(i18n("This invitation will not be encrypted."),
                                                 i18nc("@title:window", "Unencrypted Invitation"),
                                                 KGuiItem(i18nc("@action:button", "Send &Unencrypted")))
            == KMessageBox::Cancel) {
        Q_EMIT finished(ResultCanceled, i18n("Sending the invitation was canceled."));
        return;
    }
    composeAndQueue(transport, incidence, identity, msg);
}

static std::unique_ptr<KMime::Content> createInvitationContent(const QString &body, const QString &attachment, const QString &method)
{
    auto content = std::make_unique<KMime::Content>();
    if (attachment.isEmpty()) {
        content->contentType()->setMimeType("text/plain"_ba);
        content->contentType()->setCharset("utf-8"_ba);
        content->contentTransferEncoding()->setEncoding(KMime::Headers::CEquPr);
        content->contentDisposition()->setDisposition(KMime::Headers::CDinline);
        content->setBody(KMime::CRLFtoLF(body.toUtf8()));
        content->assemble();
        return content;
    }

    auto bodyPart = std::make_unique<KMime::Content>();
    bodyPart->contentType()->setMimeType("text/plain"_ba);
    bodyPart->contentType()->setCharset("utf-8"_ba);
    bodyPart->contentTransferEncoding()->setEncoding(KMime::Headers::CEquPr);
    bodyPart->contentDisposition()->setDisposition(KMime::Headers::CDinline);
    bodyPart->setBody(KMime::CRLFtoLF(body.toUtf8()));
    content->contentType()->setMimeType("multipart/alternative"_ba);
    content->contentType()->setBoundary(KMime::multiPartBoundary());
    content->appendContent(std::move(bodyPart));

    auto calendarPart = std::make_unique<KMime::Content>();
    calendarPart->contentType()->setMimeType("text/calendar"_ba);
    calendarPart->contentType()->setCharset("utf-8"_ba);
    calendarPart->contentType()->setParameter("method"_ba, method);
    calendarPart->contentTransferEncoding()->setEncoding(KMime::Headers::CEquPr);
    calendarPart->contentDisposition()->setDisposition(KMime::Headers::CDinline);
    calendarPart->setBody(KMime::CRLFtoLF(attachment.toUtf8()));
    content->appendContent(std::move(calendarPart));
    content->assemble();
    return content;
}

static std::shared_ptr<KMime::Message>
createMessageHeaders(const QString &from, const QStringList &to, const QStringList &cc, bool bccMe, const QString &subject)
{
    auto message = std::make_shared<KMime::Message>();
    message->userAgent()->fromUnicodeString(u"KOrganizer/%1"_s.arg(QString::fromLatin1(AKONADI_CALENDAR_VERSION)));
    message->from()->fromUnicodeString(from);
    message->to()->fromUnicodeString(to.join(u", "_s));
    message->cc()->fromUnicodeString(cc.join(u", "_s));
    if (bccMe) {
        message->bcc()->fromUnicodeString(from);
    }
    message->date()->setDateTime(QDateTime::currentDateTime());
    message->subject()->fromUnicodeString(subject);
    return message;
}

static void attachEntity(KMime::Message &message, const KMime::Content &entity)
{
    message.contentType()->from7BitString(entity.contentType()->as7BitString());
    if (entity.contents().empty()) {
        message.setBody(entity.body());
        return;
    }
    for (const auto *part : entity.contents()) {
        message.appendContent(part->clone());
    }
}

static void clearMessageBody(KMime::Message &message)
{
    const auto children = message.contents();
    for (auto *child : children) {
        message.takeContent(child);
    }
    message.setBody({});
}

static void setCryptoEntity(KMime::Message &message,
                            const KMime::Content &original,
                            const QByteArray &output,
                            GpgME::Protocol protocol,
                            bool sign,
                            bool encrypt,
                            const QByteArray &hashAlgorithm)
{
    clearMessageBody(message);
    const bool openPgp = protocol == GpgME::OpenPGP;
    if (encrypt && !openPgp) {
        auto contentType = message.contentType();
        contentType->setMimeType("application/pkcs7-mime"_ba);
        contentType->setParameter("smime-type"_ba, u"enveloped-data"_s);
        contentType->setParameter("name"_ba, u"smime.p7m"_s);
        message.contentDisposition()->setDisposition(KMime::Headers::CDattachment);
        message.contentDisposition()->setFilename(u"smime.p7m"_s);
        message.contentTransferEncoding()->setEncoding(KMime::Headers::CEbase64);
        message.setBody(output);
        return;
    }

    if (sign) {
        auto contentType = message.contentType();
        contentType->setMimeType("multipart/signed"_ba);
        contentType->setBoundary(KMime::multiPartBoundary());
        contentType->setParameter("protocol"_ba, openPgp ? u"application/pgp-signature"_s : u"application/pkcs7-signature"_s);
        contentType->setParameter("micalg"_ba,
                                  openPgp ? u"pgp-"_s + QString::fromLatin1(hashAlgorithm).toLower() : QString::fromLatin1(hashAlgorithm).toLower());
        message.appendContent(original.clone());
        auto signature = std::make_unique<KMime::Content>();
        signature->contentType()->setMimeType(openPgp ? "application/pgp-signature"_ba : "application/pkcs7-signature"_ba);
        signature->contentDisposition()->setDisposition(KMime::Headers::CDattachment);
        signature->contentDisposition()->setFilename(openPgp ? u"signature.asc"_s : u"smime.p7s"_s);
        signature->contentTransferEncoding()->setEncoding(openPgp ? KMime::Headers::CE7Bit : KMime::Headers::CEbase64);
        signature->setBody(output);
        message.appendContent(std::move(signature));
        return;
    }

    auto contentType = message.contentType();
    contentType->setMimeType("multipart/encrypted"_ba);
    contentType->setBoundary(KMime::multiPartBoundary());
    contentType->setParameter("protocol"_ba, u"application/pgp-encrypted"_s);
    auto version = std::make_unique<KMime::Content>();
    version->contentType()->setMimeType("application/pgp-encrypted"_ba);
    version->contentDisposition()->setDisposition(KMime::Headers::CDattachment);
    version->contentTransferEncoding()->setEncoding(KMime::Headers::CE7Bit);
    version->setBody("Version: 1"_ba);
    message.appendContent(std::move(version));
    auto ciphertext = std::make_unique<KMime::Content>();
    ciphertext->contentType()->setMimeType("application/octet-stream"_ba);
    ciphertext->contentDisposition()->setDisposition(KMime::Headers::CDattachment);
    ciphertext->contentDisposition()->setFilename(u"encrypted.asc"_s);
    ciphertext->contentTransferEncoding()->setEncoding(KMime::Headers::CE7Bit);
    ciphertext->setBody(output);
    message.appendContent(std::move(ciphertext));
}

void MailClient::composeAndQueue(const MailTransport::Transport *transport,
                                 const KCalendarCore::IncidenceBase::Ptr &incidence,
                                 const KIdentityManagementCore::Identity &identity,
                                 const MessageData &msg)
{
    std::shared_ptr<KMime::Content> content = createInvitationContent(msg.body, msg.attachment, msg.method);
    auto const message = createMessageHeaders(msg.from, msg.to, msg.cc, msg.bccMe, msg.subject);

    const bool sign = msg.sign || identity.pgpAutoSign();
    const bool encrypt = msg.encrypt || identity.pgpAutoEncrypt();
    if (!sign && !encrypt) {
        attachEntity(*message, *content);
        queueMessage(transport, incidence, identity, msg, message);
        return;
    }

    auto resolver = new Kleo::KeyResolver(encrypt, sign, GpgME::UnknownProtocol, false);
    resolver->setSender(KEmailAddress::extractEmailAddress(KEmailAddress::normalizeAddressesAndEncodeIdn(msg.from)));
    resolver->setRecipients(msg.to + msg.cc);
    QStringList signingKeys;
    if (!identity.pgpSigningKey().isEmpty()) {
        signingKeys.push_back(QString::fromLatin1(identity.pgpSigningKey()));
    }
    if (!identity.smimeSigningKey().isEmpty()) {
        signingKeys.push_back(QString::fromLatin1(identity.smimeSigningKey()));
    }
    resolver->setSigningKeys(signingKeys);
    resolver->setPreferredProtocol(identity.preferredCryptoMessageFormat().contains(u"smime"_s, Qt::CaseInsensitive) ? GpgME::CMS : GpgME::OpenPGP);

    QMap<GpgME::Protocol, QMap<QString, QStringList>> keyOverrides;
    if (!identity.pgpEncryptionKey().isEmpty()) {
        keyOverrides[GpgME::OpenPGP][msg.from].push_back(QString::fromLatin1(identity.pgpEncryptionKey()));
    }
    if (!identity.smimeEncryptionKey().isEmpty()) {
        keyOverrides[GpgME::CMS][msg.from].push_back(QString::fromLatin1(identity.smimeEncryptionKey()));
    }
    resolver->setOverrideKeys(keyOverrides);
    connect(
        resolver,
        &Kleo::KeyResolver::keysResolved,
        this,
        [this, resolver, transport, incidence, identity, msg, content = std::move(content), message, sign, encrypt](bool success, bool) {
            if (!success) {
                Q_EMIT finished(ResultQueueJobError, i18n("Could not resolve cryptographic keys for the invitation."));
                resolver->deleteLater();
                return;
            }
            const auto solution = resolver->result();
            resolver->deleteLater();
            const auto protocol = solution.protocol;
            if (protocol != GpgME::OpenPGP && protocol != GpgME::CMS) {
                Q_EMIT finished(ResultQueueJobError, i18n("No supported cryptographic protocol was selected."));
                return;
            }

            const auto config = KSharedConfig::openConfig(u"mailcomposerrc"_s);
            const KConfigGroup cryptoSettings(config, u"Composer"_s);
            if (cryptoSettings.readEntry(u"crypto-warn-when-near-expire"_s, true)) {
                Kleo::ExpiryChecker const expiryChecker{Kleo::ExpiryCheckerConfig{}.settings()};
                bool continueSending = true;
                connect(&expiryChecker,
                        &Kleo::ExpiryChecker::expiryMessage,
                        this,
                        [&continueSending](const GpgME::Key &, const QString &warning, Kleo::ExpiryChecker::ExpiryInformation, bool) {
                            if (KMessageBox::warningContinueCancel(nullptr,
                                                                   warning,
                                                                   i18nc("@title:window", "Key Expiry Warning"),
                                                                   KStandardGuiItem::cont(),
                                                                   KStandardGuiItem::cancel())
                                == KMessageBox::Cancel) {
                                continueSending = false;
                            }
                        });
                for (const auto &key : solution.signingKeys) {
                    expiryChecker.checkKey(key, Kleo::ExpiryChecker::OwnSigningKey);
                }
                const auto sender = KEmailAddress::extractEmailAddress(KEmailAddress::normalizeAddressesAndEncodeIdn(msg.from));
                for (auto it = solution.encryptionKeys.cbegin(); it != solution.encryptionKeys.cend(); ++it) {
                    const bool isOwnKey = it.key().compare(sender, Qt::CaseInsensitive) == 0;
                    const auto flags = isOwnKey ? Kleo::ExpiryChecker::OwnEncryptionKey
                                                : Kleo::ExpiryChecker::CheckFlags(Kleo::ExpiryChecker::EncryptionKey | Kleo::ExpiryChecker::CheckChain);
                    for (const auto &key : it.value()) {
                        expiryChecker.checkKey(key, flags);
                    }
                }
                if (!continueSending) {
                    Q_EMIT finished(ResultCanceled, i18n("Sending the invitation was canceled."));
                    return;
                }
            }

            std::vector<GpgME::Key> recipients;
            for (const auto &keys : solution.encryptionKeys) {
                for (const auto &key : keys) {
                    recipients.push_back(key);
                }
            }
            const auto clearText = KMime::LFtoCRLF(content->encodedContent());
            const auto *cryptoProtocol = protocol == GpgME::OpenPGP ? QGpgME::openpgp() : QGpgME::smime();
            auto const finishWithCrypto =
                [this, transport, incidence, identity, msg, content, message, protocol, sign, encrypt](const QByteArray &output,
                                                                                                       const QByteArray &hashAlgorithm) {
                    setCryptoEntity(*message, *content, output, protocol, sign, encrypt, hashAlgorithm);
                    queueMessage(transport, incidence, identity, msg, message);
                };
            auto const failCrypto = [this](const GpgME::Error &error) {
                Q_EMIT finished(ResultQueueJobError, Kleo::Formatting::errorAsString(error));
            };

            if (sign && encrypt) {
                auto job = cryptoProtocol->signEncryptJob(protocol == GpgME::OpenPGP, false);
                connect(job,
                        &QGpgME::SignEncryptJob::result,
                        this,
                        [finishWithCrypto, failCrypto](const GpgME::SigningResult &signingResult,
                                                       const GpgME::EncryptionResult &encryptionResult,
                                                       const QByteArray &cipherText,
                                                       const QString &,
                                                       const GpgME::Error &) {
                            if (signingResult.error()) {
                                failCrypto(signingResult.error());
                                return;
                            }
                            if (encryptionResult.error()) {
                                failCrypto(encryptionResult.error());
                                return;
                            }
                            const auto hash = signingResult.createdSignature(0).hashAlgorithmAsString();
                            finishWithCrypto(cipherText, hash);
                        });
                const auto error = job->start(solution.signingKeys, recipients, clearText, false);
                if (error.code()) {
                    failCrypto(error);
                }
            } else if (sign) {
                auto job = cryptoProtocol->signJob(protocol == GpgME::OpenPGP, false);
                if (protocol == GpgME::CMS) {
                    job->setOutputIsBase64Encoded(true);
                }
                connect(job,
                        &QGpgME::SignJob::result,
                        this,
                        [finishWithCrypto, failCrypto](const GpgME::SigningResult &result, const QByteArray &signature, const QString &, const GpgME::Error &) {
                            if (result.error()) {
                                failCrypto(result.error());
                                return;
                            }
                            finishWithCrypto(signature, result.createdSignature(0).hashAlgorithmAsString());
                        });
                const auto error = job->start(solution.signingKeys, clearText, GpgME::Detached);
                if (error.code()) {
                    failCrypto(error);
                }
            } else {
                auto job = cryptoProtocol->encryptJob(protocol == GpgME::OpenPGP, false);
                if (protocol == GpgME::CMS) {
                    job->setOutputIsBase64Encoded(true);
                }
                connect(
                    job,
                    &QGpgME::EncryptJob::result,
                    this,
                    [finishWithCrypto, failCrypto](const GpgME::EncryptionResult &result, const QByteArray &cipherText, const QString &, const GpgME::Error &) {
                        if (result.error()) {
                            failCrypto(result.error());
                            return;
                        }
                        finishWithCrypto(cipherText, {});
                    });
                const auto error = job->start(recipients, clearText, false);
                if (error.code()) {
                    failCrypto(error);
                }
            }
        });
    resolver->start(showKeyApprovalDialog(), nullptr);
}

void MailClient::handleQueueJobFinished(KJob *job)
{
    if (job->error()) {
        qCritical() << "Error queueing message:" << job->errorText();
        Q_EMIT finished(ResultQueueJobError, i18n("Error queuing message in outbox: %1", job->errorText()));
    } else {
        Q_EMIT finished(ResultSuccess, QString());
    }
}

bool MailClient::showKeyApprovalDialog() const
{
    const auto config = KSharedConfig::openConfig(u"mailcomposerrc"_s);
    const KConfigGroup settings(config, u"Composer"_s);
    return settings.readEntry(u"crypto-show-keys-for-approval"_s, true);
}

#include "moc_mailclient_p.cpp"
