// SPDX-License-Identifier: GPL-2.0-only
/* Qualcomm QMI Location service, periodic NMEA output. */
#include <linux/delay.h>
#include <linux/gnss.h>
#include <linux/module.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>

#define DMS_SERVICE		2
#define DMS_GET_MODE		0x2d
#define DMS_SET_MODE		0x2e
#define DMS_ONLINE		0
#define DMS_SHUTTING_DOWN	5

#define LOC_SERVICE		0x10
#define LOC_EVENTS		0x21
#define LOC_START		0x22
#define LOC_STOP		0x23
#define LOC_NMEA		0x26
#define LOC_INJECT_UTC		0x38
#define LOC_SET_LOCK		0x3a
#define LOC_GET_LOCK		0x3b
#define LOC_GET_TYPES		0x3f
#define LOC_SET_MODE		0x4a
#define LOC_GET_MODE		0x4b
#define LOC_MODE_STANDALONE	4
#define LOC_LOCK_MI		BIT(0)
#define LOC_LOCK_MT		BIT(1)
#define LOC_SET_TYPES		0x3e
#define LOC_NMEA_EVENT		BIT_ULL(2)
#define LOC_NMEA_TYPES		GENMASK(3, 0) /* GGA, RMC, GSV, GSA */
#define LOC_SESSION		1
#define LOC_MAX_SENTENCE	256

struct loc_start {
	u8 session;
	u32 recurrence;
	u32 accuracy;
	u32 intermediate;
	u32 interval_ms;
};

/* Single receiver. GNSS core serializes first open and last close. */
static struct gnss_device *receiver;
static struct qmi_handle client;
static struct sockaddr_qrtr server, dms;
static DECLARE_COMPLETION(found);
static bool streaming;

static bool lost_server;
static bool dedicated_mpss;
module_param(dedicated_mpss, bool, 0444);
MODULE_PARM_DESC(dedicated_mpss, "Use the dedicated SM-T733 GNSS firmware");

struct loc_events {
	u64 mask;
	char name[5];
	u32 type;
};

struct loc_utc {
	u64 utc_ms;
	u32 uncertainty_ms;
};

struct loc_txn {
	struct qmi_txn txn;
	const struct sockaddr_qrtr *peer;
	u16 msg;
	u8 mode;
};

static struct {
	u32 lock;
	u32 types;
	u32 mode;
	bool restore_lock;
	bool restore_types;
	bool restore_mode;
	bool stop_session;
} saved;

/* LOC configuration indications are matched by message ID, not transaction ID. */
static DEFINE_MUTEX(ind_lock);
static DECLARE_COMPLETION(ind_done);
static u16 ind_msg;
static int ind_status;
static u64 ind_value;

static const struct qmi_elem_info events_ei[] = {
	{ QMI_UNSIGNED_8_BYTE, 1, sizeof(u64), NO_ARRAY, 1 },
	{}
};

static const struct qmi_elem_info u32_ei[] = {
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 1 },
	{}
};

static const struct qmi_elem_info start_ei[] = {
	{ QMI_UNSIGNED_1_BYTE, 1, sizeof(u8), NO_ARRAY, 1 },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x10,
	  offsetof(struct loc_start, recurrence) },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x13,
	  offsetof(struct loc_start, interval_ms) },
	{}
};

static const struct qmi_elem_info u8_ei[] = {
	{ QMI_UNSIGNED_1_BYTE, 1, sizeof(u8), NO_ARRAY, 1 },
	{}
};

static const struct qmi_elem_info dedicated_events_ei[] = {
	{ QMI_UNSIGNED_8_BYTE, 1, sizeof(u64), NO_ARRAY, 1 },
	{ QMI_STRING, 4, sizeof(char), NO_ARRAY, 0x10,
	  offsetof(struct loc_events, name) },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x11,
	  offsetof(struct loc_events, type) },
	{}
};

static const struct qmi_elem_info dedicated_start_ei[] = {
	{ QMI_UNSIGNED_1_BYTE, 1, sizeof(u8), NO_ARRAY, 1 },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x10,
	  offsetof(struct loc_start, recurrence) },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x11,
	  offsetof(struct loc_start, accuracy) },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x12,
	  offsetof(struct loc_start, intermediate) },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 0x13,
	  offsetof(struct loc_start, interval_ms) },
	{}
};

static const struct qmi_elem_info utc_ei[] = {
	{ QMI_UNSIGNED_8_BYTE, 1, sizeof(u64), NO_ARRAY, 1 },
	{ QMI_UNSIGNED_4_BYTE, 1, sizeof(u32), NO_ARRAY, 2,
	  offsetof(struct loc_utc, uncertainty_ms) },
	{}
};

static struct sockaddr_qrtr loc_address(const struct qmi_service *svc)
{
	return (struct sockaddr_qrtr) {
		.sq_family = AF_QIPCRTR,
		.sq_node = svc->node,
		.sq_port = svc->port,
	};
}

static bool loc_same_peer(const struct sockaddr_qrtr *a,
			  const struct sockaddr_qrtr *b)
{
	return a->sq_family == b->sq_family && a->sq_node == b->sq_node &&
	       a->sq_port == b->sq_port;
}

static int loc_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct qmi_service *other;
	unsigned int peer_service;

	if (server.sq_port || !svc->port)
		return -ENODEV;

	if (!dedicated_mpss) {
		if (svc->service != LOC_SERVICE)
			return -ENODEV;
		server = loc_address(svc);
		complete(&found);
		return 0;
	}

	if (svc->service == LOC_SERVICE)
		peer_service = DMS_SERVICE;
	else if (svc->service == DMS_SERVICE)
		peer_service = LOC_SERVICE;
	else
		return -ENODEV;

	/* The QMI core retains accepted announcements until the sender leaves. */
	list_for_each_entry(other, &qmi->lookup_results, list_node) {
		if (other->service != peer_service || other->node != svc->node)
			continue;
		server = loc_address(svc->service == LOC_SERVICE ? svc : other);
		dms = loc_address(svc->service == DMS_SERVICE ? svc : other);
		complete(&found);
		break;
	}
	return 0;
}

static void loc_server_gone(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct sockaddr_qrtr addr = loc_address(svc);

	if (loc_same_peer(&addr, &server) || loc_same_peer(&addr, &dms))
		WRITE_ONCE(lost_server, true);
}

static const u8 *loc_tlv(const u8 *payload, size_t len, u8 type, size_t *size)
{
	const u8 *value = NULL;
	u16 n;

	while (len >= 3) {
		n = get_unaligned_le16(payload + 1);
		if (n > len - 3)
			return NULL;
		if (*payload == type) {
			if (value)
				return NULL;
			value = payload + 3;
			*size = n;
		}
		payload += 3 + n;
		len -= 3 + n;
	}

	return len ? NULL : value;
}

static void loc_response(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			 const struct qmi_header *hdr, size_t len)
{
	struct loc_txn *req;
	struct qmi_txn *txn;
	const u8 *value;
	size_t size;

	mutex_lock(&qmi->txn_lock);
	txn = idr_find(&qmi->txns, le16_to_cpu(hdr->txn_id));
	if (!txn) {
		mutex_unlock(&qmi->txn_lock);
		return;
	}
	req = container_of(txn, struct loc_txn, txn);
	mutex_lock(&txn->lock);
	mutex_unlock(&qmi->txn_lock);

	if (completion_done(&txn->completion) || req->msg != le16_to_cpu(hdr->msg_id) ||
	    !loc_same_peer(sq, req->peer))
		goto unlock;

	value = loc_tlv((const u8 *)(hdr + 1), len, 2, &size);
	if (!value || size != 4) {
		txn->result = -EPROTO;
	} else if (get_unaligned_le16(value)) {
		dev_warn_ratelimited(&receiver->dev, "QMI %#x failed: error %u\n",
				     req->msg, get_unaligned_le16(value + 2));
		txn->result = -EREMOTEIO;
	} else if (req->msg == DMS_GET_MODE) {
		value = loc_tlv((const u8 *)(hdr + 1), len, 1, &size);
		txn->result = value && size == 1 ? 0 : -EPROTO;
		if (!txn->result)
			req->mode = *value;
	} else {
		txn->result = 0;
	}
	complete(&txn->completion);
unlock:
	mutex_unlock(&txn->lock);
}

static void loc_nmea(const u8 *payload, size_t len)
{
	char sentence[LOC_MAX_SENTENCE + 1];
	const u8 *value;
	size_t size;

	if (!READ_ONCE(streaming))
		return;
	value = loc_tlv(payload, len, 1, &size);
	if (!value || !size || size > LOC_MAX_SENTENCE || value[0] != '$')
		return;

	size = strnlen(value, size);
	memcpy(sentence, value, size);
	if (sentence[size - 1] != '\n')
		sentence[size++] = '\n';
	gnss_insert_raw(receiver, sentence, size);
}

static void loc_indication(u16 msg, const u8 *payload, size_t len)
{
	const u8 *value;
	size_t size;

	if (msg == LOC_NMEA) {
		loc_nmea(payload, len);
		return;
	}

	mutex_lock(&ind_lock);
	if (msg != ind_msg || !ind_msg || completion_done(&ind_done))
		goto unlock;

	value = loc_tlv(payload, len, 1, &size);
	if (!value || size != 4) {
		ind_status = -EPROTO;
	} else if (get_unaligned_le32(value)) {
		dev_warn_ratelimited(&receiver->dev, "LOC %#x status %u\n",
				     msg, get_unaligned_le32(value));
		ind_status = -EREMOTEIO;
	} else if (msg == LOC_GET_LOCK) {
		/* SM-T733 reports a 64-bit lock bitmap instead of the enum. */
		value = loc_tlv(payload, len, 0x12, &size);
		ind_status = value && size == 8 ? 0 : -EPROTO;
		if (!ind_status)
			ind_value = get_unaligned_le64(value);
	} else if (msg == LOC_GET_TYPES || msg == LOC_GET_MODE) {
		value = loc_tlv(payload, len, 0x10, &size);
		ind_status = value && size == 4 ? 0 : -EPROTO;
		if (!ind_status)
			ind_value = get_unaligned_le32(value);
	} else {
		ind_status = 0;
	}
	complete(&ind_done);
unlock:
	mutex_unlock(&ind_lock);
}

static void loc_message(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			const void *data, size_t len)
{
	const struct qmi_header *hdr = data;

	if (len < sizeof(*hdr) || READ_ONCE(lost_server))
		return;
	len -= sizeof(*hdr);
	if (len != le16_to_cpu(hdr->msg_len))
		return;

	if (hdr->type == QMI_RESPONSE)
		loc_response(qmi, sq, hdr, len);
	else if (hdr->type == QMI_INDICATION && loc_same_peer(sq, &server))
		loc_indication(le16_to_cpu(hdr->msg_id), (const u8 *)(hdr + 1), len);
}

static const struct qmi_ops loc_ops = {
	.new_server = loc_server,
	.del_server = loc_server_gone,
	.msg_handler = loc_message,
};

static int loc_request(struct sockaddr_qrtr *peer, u16 msg,
		       const struct qmi_elem_info *ei, const void *data, u8 *mode)
{
	struct loc_txn req = { .peer = peer, .msg = msg };
	int ret;

	if (READ_ONCE(lost_server))
		return -ENODEV;
	ret = qmi_txn_init(&client, &req.txn, NULL, NULL);
	if (ret < 0)
		return ret;
	ret = qmi_send_request(&client, peer, &req.txn, msg, 32, ei, data);
	if (ret < 0) {
		qmi_txn_cancel(&req.txn);
		return ret;
	}
	ret = qmi_txn_wait(&req.txn, 2 * HZ);
	if (!ret && mode)
		*mode = req.mode;
	return ret;
}

static int loc_config(u16 msg, const struct qmi_elem_info *ei,
		      const void *data, u64 *value)
{
	int ret;

	mutex_lock(&ind_lock);
	reinit_completion(&ind_done);
	ind_msg = msg;
	ind_value = 0;
	mutex_unlock(&ind_lock);

	ret = loc_request(&server, msg, ei, data, NULL);
	if (!ret && !wait_for_completion_timeout(&ind_done, 2 * HZ))
		ret = -ETIMEDOUT;

	mutex_lock(&ind_lock);
	ind_msg = 0;
	if (!ret) {
		ret = ind_status;
		if (!ret && value)
			*value = ind_value;
	}
	mutex_unlock(&ind_lock);
	return ret;
}

static int loc_dms_online(void)
{
	u8 mode, online = DMS_ONLINE;
	int i, ret;

	ret = loc_request(&dms, DMS_GET_MODE, NULL, NULL, &mode);
	if (ret || mode == DMS_ONLINE)
		return ret;
	if (mode != DMS_SHUTTING_DOWN)
		return -EHOSTDOWN;

	/* SM-T733 cold starts in mode 5, even with LOC already published. */
	ret = loc_request(&dms, DMS_SET_MODE, u8_ei, &online, NULL);
	if (ret)
		return ret;
	for (i = 0; i < 10; i++) {
		ret = loc_request(&dms, DMS_GET_MODE, NULL, NULL, &mode);
		if (ret || mode == DMS_ONLINE)
			return ret;
		msleep(100);
	}
	return -EHOSTDOWN;
}

static int loc_setup_dedicated(void)
{
	struct loc_events events = { .mask = LOC_NMEA_EVENT, .name = "T733", .type = 1 };
	struct loc_utc utc = { .uncertainty_ms = 60000 };
	u32 types = LOC_NMEA_TYPES, mode = LOC_MODE_STANDALONE;
	u64 lock, value;
	u32 new_lock;
	int ret;

	ret = loc_dms_online();
	if (ret)
		return ret;
	ret = loc_config(LOC_GET_LOCK, NULL, NULL, &lock);
	if (ret)
		return ret;
	if (lock & ~(u64)(LOC_LOCK_MI | LOC_LOCK_MT))
		return -EPROTO;
	ret = loc_config(LOC_GET_TYPES, NULL, NULL, &value);
	if (ret)
		return ret;
	saved.types = value;
	ret = loc_config(LOC_GET_MODE, NULL, NULL, &value);
	if (ret)
		return ret;
	saved.mode = value;

	if (lock & LOC_LOCK_MI) {
		/* The setter's enum is one greater than the reported bitmap. */
		saved.lock = lock + 1;
		new_lock = (lock & LOC_LOCK_MT) + 1;
		saved.restore_lock = true;
		ret = loc_config(LOC_SET_LOCK, u32_ei, &new_lock, NULL);
		if (ret)
			return ret;
	}
	ret = loc_request(&server, LOC_EVENTS, dedicated_events_ei, &events, NULL);
	if (ret)
		return ret;
	if (saved.types != types) {
		saved.restore_types = true;
		ret = loc_config(LOC_SET_TYPES, u32_ei, &types, NULL);
		if (ret)
			return ret;
	}
	utc.utc_ms = div_u64(ktime_get_real_ns(), NSEC_PER_MSEC);
	/* An incorrect RTC should not prevent an unassisted cold start. */
	if (utc.utc_ms >= 1577836800000ULL) {
		ret = loc_config(LOC_INJECT_UTC, utc_ei, &utc, NULL);
		if (ret)
			dev_dbg(&receiver->dev, "LOC UTC injection failed: %d\n", ret);
	}
	if (saved.mode != mode) {
		saved.restore_mode = true;
		ret = loc_config(LOC_SET_MODE, u32_ei, &mode, NULL);
		if (ret)
			return ret;
	}
	return 0;
}

static void loc_restore(u16 msg, u32 value)
{
	int ret;

	ret = loc_config(msg, u32_ei, &value, NULL);
	if (ret)
		dev_warn(&receiver->dev, "LOC %#x restore failed: %d\n", msg, ret);
}

static void loc_close(struct gnss_device *gdev)
{
	u8 session = LOC_SESSION;

	WRITE_ONCE(streaming, false);
	if (saved.stop_session && loc_request(&server, LOC_STOP, u8_ei, &session, NULL))
		dev_warn(&gdev->dev, "LOC stop failed, releasing client\n");
	if (saved.restore_mode)
		loc_restore(LOC_SET_MODE, saved.mode);
	if (saved.restore_types)
		loc_restore(LOC_SET_TYPES, saved.types);
	if (saved.restore_lock)
		loc_restore(LOC_SET_LOCK, saved.lock);
	qmi_handle_release(&client);
}

static int loc_open(struct gnss_device *gdev)
{
	struct loc_start start = { LOC_SESSION, 1, 1, 1, 1000 };
	u64 events = LOC_NMEA_EVENT;
	u32 types = LOC_NMEA_TYPES;
	int ret;

	server = (struct sockaddr_qrtr){};
	dms = (struct sockaddr_qrtr){};
	memset(&saved, 0, sizeof(saved));
	WRITE_ONCE(lost_server, false);
	reinit_completion(&found);
	ret = qmi_handle_init(&client, 512, &loc_ops, NULL);
	if (ret)
		return ret;
	if (dedicated_mpss) {
		ret = qmi_add_lookup(&client, DMS_SERVICE, 0, 0);
		if (ret)
			goto release;
	}
	ret = qmi_add_lookup(&client, LOC_SERVICE, 0, 0);
	if (ret)
		goto release;
	/* MPSS can take over 30 seconds to publish LOC after a cold start. */
	ret = wait_for_completion_interruptible_timeout(&found, 60 * HZ);
	if (ret <= 0) {
		ret = ret ?: -ETIMEDOUT;
		goto release;
	}
	if (dedicated_mpss) {
		ret = loc_setup_dedicated();
	} else {
		ret = loc_request(&server, LOC_EVENTS, events_ei, &events, NULL);
		if (!ret)
			ret = loc_request(&server, LOC_SET_TYPES, u32_ei, &types, NULL);
	}
	if (ret)
		goto release;
	saved.stop_session = true;
	ret = loc_request(&server, LOC_START, dedicated_mpss ? dedicated_start_ei : start_ei,
			  &start, NULL);
	if (!ret) {
		WRITE_ONCE(streaming, true);
		return 0;
	}

release:
	dev_dbg(&gdev->dev, "LOC open failed: %d\n", ret);
	loc_close(gdev);
	return ret;
}

static const struct gnss_operations loc_gnss_ops = {
	.open = loc_open,
	.close = loc_close,
};

static int __init loc_init(void)
{
	int ret;

	receiver = gnss_allocate_device(NULL);
	if (!receiver)
		return -ENOMEM;
	receiver->type = GNSS_TYPE_NMEA;
	receiver->ops = &loc_gnss_ops;
	ret = gnss_register_device(receiver);
	if (ret)
		gnss_put_device(receiver);
	return ret;
}
module_init(loc_init);

static void __exit loc_exit(void)
{
	gnss_deregister_device(receiver);
	gnss_put_device(receiver);
}
module_exit(loc_exit);

MODULE_DESCRIPTION("Qualcomm QMI LOC GNSS receiver");
MODULE_LICENSE("GPL");
