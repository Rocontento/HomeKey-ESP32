#include "Pn532Reader.hpp"
#include "esp_log.h"
#include "pn532_cxx/transaction.hpp"
#include <array>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

Pn532Reader::Pn532Reader(const std::array<uint8_t, 4>& gpioPins, const std::array<uint8_t, 18>& ecpData)
    : m_ecpData(ecpData),
      m_gpioPins(gpioPins) {}

Pn532Reader::~Pn532Reader() {
    stop();
}

/**
 * @brief Initialize the PN532 reader and configure RF settings.
 *
 * Allocates the SPI transport and frontend if not already created,
 * establishes communication with the chip, verifies firmware version,
 * and sets up RF configurations. Releases resources via stop()
 * if any initialization step fails.
 *
 * @return true if initialization succeeded, false otherwise.
 */
bool Pn532Reader::init() {
    if (!m_transport) {
        m_transport = new pn532::SpiTransport(
            GPIO_NUM_NC,
            static_cast<gpio_num_t>(m_gpioPins[2]),  // MISO
            static_cast<gpio_num_t>(m_gpioPins[3]),  // MOSI
            static_cast<gpio_num_t>(m_gpioPins[1]),  // SCK
            static_cast<gpio_num_t>(m_gpioPins[0])   // SS
        );
    }
    if (!m_frontend) {
        m_frontend = new pn532::Frontend(*m_transport);
    }

    if (auto status = m_frontend->begin(); status != pn532::Status::SUCCESS){
        ESP_LOGE(TAG, "Error establishing PN532 connection. (err=%d)", static_cast<int>(status));
        stop();
        return false;
    }
    if (auto versiondata = m_frontend->GetFirmwareVersion()) {
      ESP_LOGI(TAG, "Found chip PN532, Firmware ver. %d.%d",
              (versiondata.value() >> 24) & 0xFF, (versiondata.value() >> 16) & 0xFF);
      m_connected = true;
      m_fwMajor = static_cast<uint8_t>((versiondata.value() >> 24) & 0xFF);
      m_fwMinor = static_cast<uint8_t>((versiondata.value() >> 16) & 0xFF);
    } else {
        ESP_LOGE(TAG, "Error establishing PN532 connection.");
        stop();
        return false;
    }

    if (m_frontend->RFConfiguration(0x01, {0x03}) != pn532::Status::SUCCESS) {
        stop();
        return false;
    }
    if (m_frontend->setPassiveActivationRetries(0) != pn532::Status::SUCCESS) {
        stop();
        return false;
    }
    if (m_frontend->RFConfiguration(0x02, {0x00, 0x0B, 0x10}) != pn532::Status::SUCCESS) {
        stop();
        return false;
    }
    if (m_frontend->RFConfiguration(0x04, {0xFF}) != pn532::Status::SUCCESS) {
        stop();
        return false;
    }

    ESP_LOGI(TAG, "Reader initialized. Waiting for tags...");
    return true;
}

void Pn532Reader::stop() {
    if (m_frontend) {
        delete m_frontend;
        m_frontend = nullptr;
    }
    if (m_transport) {
        delete m_transport;
        m_transport = nullptr;
    }
    m_connected = false;
    m_fwMajor = 0;
    m_fwMinor = 0;
}

bool Pn532Reader::isConnected() const {
    return m_connected;
}

bool Pn532Reader::beginDiscovery() {
    // PN532 discovery is implicitly started by pollForTag.
    // We just ensure passive activation retries are cleared.
    if (m_frontend) {
        (void)m_frontend->setPassiveActivationRetries(0);
    }
    return true;
}

bool Pn532Reader::pollForTag(std::vector<uint8_t>& uid,
                             std::array<uint8_t, 2>& atqa,
                             uint8_t& sak,
                             uint32_t timeoutMs) {
    if (!m_frontend) return false;
    uint8_t sel_res = 0;
    m_pollRes.clear();
    (void)m_frontend->InCommunicateThru(m_ecpData, m_pollRes, 50);
    uid.clear();
    const pn532::Status status = m_frontend->InListPassiveTarget(
        0x0, uid, atqa, sel_res, timeoutMs);
    sak = sel_res;
    return status == pn532::Status::SUCCESS;
}

bool Pn532Reader::isTagStillPresent() {
    if (!m_frontend) return false;
    releaseTag();
    m_pollUid.clear();
    std::array<uint8_t, 2> atqa;
    uint8_t sak;
    pn532::Status status = m_frontend->InListPassiveTarget(0x00, m_pollUid, atqa, sak);
    return status == pn532::Status::SUCCESS;
}

void Pn532Reader::releaseTag() {
    if (m_frontend) {
        (void)m_frontend->InRelease(1);
        (void)m_frontend->setPassiveActivationRetries(0);
    }
}

void Pn532Reader::endDiscovery() {
    // No explicit discovery stop required for PN532.
}

void Pn532Reader::resetField() {
    if (!m_frontend) return;
    // RFConfiguration CfgItem 0x01: bit0 = RF field on, bit1 = AutoRFCA.
    // Drop the carrier for a few ms so the phone sees a real field reset
    // (ISO 14443 requires >5 ms) and forgets the broken ISO-DEP session,
    // then restore the same setting init() uses.
    (void)m_frontend->RFConfiguration(0x01, {0x02});
    vTaskDelay(pdMS_TO_TICKS(10));
    (void)m_frontend->RFConfiguration(0x01, {0x03});
}

namespace {
const char* pn532ErrorName(uint8_t code) {
    switch (code) {
        case 0x01: return "timeout, no answer from the tag";
        case 0x02: return "CRC error in the tag response";
        case 0x03: return "parity error in the tag response";
        case 0x04: return "bit-count error during anticollision";
        case 0x05: return "framing error";
        case 0x07: return "RF buffer overflow";
        case 0x0A: return "RF field never switched on";
        case 0x0B: return "RF protocol error";
        case 0x0D: return "antenna overheating";
        case 0x0E: return "internal buffer overflow";
        case 0x13: return "invalid parameter / DEP frame";
        case 0x25: return "command not acceptable in this state";
        case 0x26: return "operation not allowed in this configuration";
        case 0x29: return "target released the link";
        case 0x2A: return "card ID mismatch";
        case 0x2B: return "the card disappeared from the field";
        case 0x2D: return "over-current detected";
        default:   return "unknown";
    }
}
}  // namespace

bool Pn532Reader::exchangeApdu(const std::vector<uint8_t>& send,
                               std::vector<uint8_t>& recv,
                               uint32_t timeoutMs) {
    if (!m_frontend || send.size() > 255) return false;
    recv.clear();
    pn532::Status status = m_frontend->InDataExchange(send, recv, timeoutMs);
    if (status != pn532::Status::SUCCESS) {
        ESP_LOGW(TAG, "InDataExchange transport failure (status=%d, apdu=%02X%02X)",
                 static_cast<int>(status), send.size() > 0 ? send[0] : 0,
                 send.size() > 1 ? send[1] : 0);
        return false;
    }
    // Response layout: [0x41] [PN532 status] [card data...]
    if (recv.size() < 2) {
        ESP_LOGW(TAG, "InDataExchange short frame (%zu bytes)", recv.size());
        recv.clear();
        return false;
    }
    // Low 6 bits carry the PN532 error code (0x00 = OK). See PN532 User
    // Manual table 15: 0x01 timeout, 0x02 CRC, 0x03 parity, 0x05 framing,
    // 0x0B RF protocol error, 0x29 target released, 0x2B card disappeared.
    const uint8_t pn532Err = recv[1] & 0x3F;
    if (pn532Err != 0x00) {
        // Named here because the numeric code alone says nothing about where
        // to look: 0x01/0x02/0x03 are all "the RF link is marginal" (antenna
        // tuning, coupling distance, supply droop), while 0x29/0x2B mean the
        // phone simply left the field.
        ESP_LOGW(TAG, "InDataExchange PN532 error 0x%02X (%s) (apdu=%02X%02X)",
                 pn532Err, pn532ErrorName(pn532Err),
                 send.size() > 0 ? send[0] : 0, send.size() > 1 ? send[1] : 0);
        recv.clear();
        return false;
    }
    recv.erase(recv.begin(), recv.begin() + 2);
    return true;
}

bool Pn532Reader::healthCheck() {
    if (!m_frontend) {
        m_connected = false;
        return false;
    }
    pn532::Status status = m_frontend->WriteRegister({0x63, 0x3d, 0x0});
    if (status != pn532::Status::SUCCESS) {
        m_connected = false;
        m_fwMajor = 0;
        m_fwMinor = 0;
        return false;
    }
    return true;
}
