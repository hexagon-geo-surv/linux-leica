// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2025 Pengutronix

/*
 * Hexagon Geosystems TLV NVMEM cells provider
 *
 * The header is missing the information about the overall TLV size
 * and a global CRC. Therefore readout the TLV entries chunk wise albeit
 * this may not be the most efficient solution. Furthermore an early CRC check
 * can't be performed.
 *
 * Based on the Linux onie-tlv nvmem-layout driver
 * written by: Miquel Raynal <miquel.raynal@bootlin.com>
 * and the Barebox Hexagon Geosystems nvmem-layout driver
 * written by: Marco Felsch <m.felsch@pengutronix.de>
 */

#include <linux/bitfield.h>
#include <linux/crc8.h>
#include <linux/etherdevice.h>
#include <linux/list.h>
#include <linux/nvmem-consumer.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "hgs-tlv-crc16.h"

#define HGS_TLV_HDR_ID		0xb7e839
#define HGS_TLV_HDR_ID_MASK	GENMASK(31, 8)
#define HGS_TLV_HDR_ID_VER_MASK	GENMASK(7, 0)

#define HGS_TLV_CRC8_POLY	0xd5
#define HGS_TLV_DATA_CRC_SZ	2

/* Number of attempts to read a record, the I2C link may be flaky */
#define HGS_TLV_MAX_TRIES	4

/* enum hgs_tag - Hexagon Geosystems TLV tag id */
enum hgs_tag {
	/* Tag used to mark a record as unused */
	HGS_TAG_EMPTY_RECORD		= 0,

	/* Manufacture tags range: 001-999 */
	HGS_TAG_BOARD_ID		= 1,
	HGS_TAG_EMS_FW_MATERIAL_NUM	= 2,

	/* OS tags range: 1000-1999 */
	HGS_TAG_HOSTNAME		= 1000,
	HGS_TAG_MAC_ADDRESS_ETH		= 1001,

	/* Hardware features tags range: 10000-10999 */
	HGS_TAG_REFLESS_EDM		= 10000,
	HGS_TAG_BLUETOOTH		= 10001,
	HGS_TAG_WIFI			= 10002,
	HGS_TAG_AUTO_HEIGHT		= 10003,
	HGS_TAG_EGL			= 10004,
	HGS_TAG_ATR			= 10005,
	HGS_TAG_AUTO_FOCUS		= 10006,
	HGS_TAG_POWER_SEARCH		= 10007,
	HGS_TAG_IMAGING_CAM_PAC		= 10008,
	HGS_TAG_IMAGING_CAM_OAC		= 10009,
	HGS_TAG_DISPLAY1		= 10010,
	HGS_TAG_DISPLAY2		= 10011,
	HGS_TAG_GREEN_LASER		= 10012,
	HGS_TAG_EDM			= 10013,
	HGS_TAG_CELLULAR		= 10014,
	HGS_TAG_AUTOCOLLIMATION		= 10015,

	/* Custom tags; range: 50000- 0xfffe */
	HGS_TAG_SERIAL_NUMBER		= 50000,
	HGS_TAG_RADIO_COMBO_REV		= 50001,
	HGS_TAG_EQUIPMENT_NUMBER	= 50002,
	HGS_TAG_ARTICLE_NUMBER		= 50003,
	HGS_TAG_SENSOR_TYPE		= 50004,
	HGS_TAG_INSTRUMENT_NAME		= 50005,
	HGS_TAG_USE_MCU_DEVS		= 50006,
	HGS_TAG_TELESCOPE		= 50007,
	HGS_TAG_HZ_AXIS			= 50008,

	/* Last tag in a section, used to detect end of storage section. */
	HGS_TAG_END			= 0xffff
};

enum hgs_storage_section {
	HGS_MAIN_SECTION,
	HGS_BACKUP_SECTION
};

static const char *hgs_tlv_cell_name(enum hgs_tag tag)
{
	switch (tag) {
	case HGS_TAG_BOARD_ID:
		return "board-id";
	case HGS_TAG_EMS_FW_MATERIAL_NUM:
		return "ems-material-number";
	case HGS_TAG_HOSTNAME:
		return "hostname";
	case HGS_TAG_MAC_ADDRESS_ETH:
		return "mac-address";
	case HGS_TAG_REFLESS_EDM:
		return "reflectorless-edm-feature";
	case HGS_TAG_BLUETOOTH:
		return "bluetooth-feature";
	case HGS_TAG_WIFI:
		return "wifi-feature";
	case HGS_TAG_AUTO_HEIGHT:
		return "auto-height-feature";
	case HGS_TAG_EGL:
		return "electric-guide-light-feature";
	case HGS_TAG_ATR:
		return "autom-target-recognition-feature";
	case HGS_TAG_AUTO_FOCUS:
		return "auto-focus-feature";
	case HGS_TAG_POWER_SEARCH:
		return "power-search-feature";
	case HGS_TAG_IMAGING_CAM_PAC:
		return "panorama-camera-feature";
	case HGS_TAG_IMAGING_CAM_OAC:
		return "on-axis-camera-feature";
	case HGS_TAG_DISPLAY1:
		return "display1-feature";
	case HGS_TAG_DISPLAY2:
		return "display2-feature";
	case HGS_TAG_GREEN_LASER:
		return "construction-pointing-laser-feature";
	case HGS_TAG_EDM:
		return "edm-feature";
	case HGS_TAG_CELLULAR:
		return "cellular-feature";
	case HGS_TAG_AUTOCOLLIMATION:
		return "autocollimation-feature";
	case HGS_TAG_SERIAL_NUMBER:
		return "serial-number";
	case HGS_TAG_RADIO_COMBO_REV:
		return "radio-combo-revision";
	case HGS_TAG_EQUIPMENT_NUMBER:
		return "equipment-number";
	case HGS_TAG_ARTICLE_NUMBER:
		return "article-number";
	case HGS_TAG_SENSOR_TYPE:
		return "sensor-type";
	case HGS_TAG_INSTRUMENT_NAME:
		return "instrument-name";
	case HGS_TAG_USE_MCU_DEVS:
		return "mcu-devs-feature";
	case HGS_TAG_TELESCOPE:
		return "telescope";
	case HGS_TAG_HZ_AXIS:
		return "hz-axis";
	default:
		return NULL;
	}
}

/**
 * struct hgs_tlv_hdr - Hexagon Geosystems TLV header
 * @magic:	The Magic Word is used to identify the TLV storage format
 * @main_sec:	Offset to the main storage section
 * @backup_sec:	Offset to the redundant backup storage section
 * @reserved:	Reserved for future use
 */
struct hgs_tlv_hdr {
	__be32 magic;
	__be32 main_sec;
	__be32 backup_sec;
	__be32 reserved;
} __packed;

/**
 * struct hgs_tlv - TLV entry/record header
 * @tag:	Identifier, what kind of data is represented
 * @length:	Entry/record size (incl. this header, data, data-crc)
 * @crc:	Header CRC-8
 */
struct hgs_tlv {
	__be16 tag;
	__be16 length;
	u8 crc;
} __packed;

/* Smallest record that can carry payload: header + 1 data byte + data CRC */
#define HGS_TLV_MIN_LEN		(sizeof(struct hgs_tlv) + HGS_TLV_DATA_CRC_SZ + 1)

/**
 * struct hgs_tlv_rec - Last record found for a tag within one section
 * @entry:	List item
 * @tag:	TLV tag id
 * @offset:	Offset of the record header
 * @len:	Record length as stored in the header
 */
struct hgs_tlv_rec {
	struct list_head entry;
	enum hgs_tag tag;
	u32 offset;
	u16 len;
};

static u16 hgs_tlv_crc16_byte(u16 crc, const u8 data)
{
	return (crc >> 8) ^ hgs_tlv_crc16_table[(crc ^ data) & 0xff];
}

/* Computes a complete CRC-16/DNP including the final xorout, not chainable */
static u16 hgs_tlv_crc16(const u8 *buffer, size_t len)
{
	u16 crc = 0;

	while (len--)
		crc = hgs_tlv_crc16_byte(crc, *buffer++);
	return crc ^ 0xffff;
}

DECLARE_CRC8_TABLE(hgs_tlv_crc8_table);

static const char *hgs_section_to_string(enum hgs_storage_section section)
{
	return section == HGS_MAIN_SECTION ? "main" : "backup";
}

static bool hgs_tlv_crc_is_valid(const struct hgs_tlv *tlv)
{
	u8 crc;

	crc = crc8(hgs_tlv_crc8_table, (const u8 *)tlv,
		   sizeof(*tlv) - sizeof(tlv->crc), 0);

	return crc == tlv->crc;
}

/*
 * Verify the CRC-16 trailing the record payload.
 *
 * Return: 0 if the payload is intact, -EBADMSG if the CRC does not match, or
 * another negative errno if the payload could not be verified at all.
 */
static int hgs_data_crc_is_valid(struct device *dev, struct nvmem_device *nvmem,
				 u32 offset, size_t len)
{
	u16 data_crc, calc_crc;
	size_t data_sz;
	u8 *buf;
	int ret;

	if (len <= HGS_TLV_DATA_CRC_SZ)
		return -EINVAL;

	data_sz = len - HGS_TLV_DATA_CRC_SZ;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = nvmem_device_read(nvmem, offset, len, buf);
	if (ret < 0) {
		dev_warn(dev, "Error failed to read TLV data at:%#x\n", offset);
		goto out;
	}

	data_crc = get_unaligned_be16(buf + data_sz);
	calc_crc = hgs_tlv_crc16(buf, data_sz);

	ret = data_crc == calc_crc ? 0 : -EBADMSG;
out:
	kfree(buf);

	return ret;
}

static struct hgs_tlv_rec *hgs_tlv_find_rec(enum hgs_tag tag,
					    struct list_head *recs)
{
	struct hgs_tlv_rec *rec;

	list_for_each_entry(rec, recs, entry)
		if (rec->tag == tag)
			return rec;

	return NULL;
}

static void hgs_tlv_free_recs(struct list_head *recs)
{
	struct hgs_tlv_rec *rec, *tmp;

	list_for_each_entry_safe(rec, tmp, recs, entry) {
		list_del(&rec->entry);
		kfree(rec);
	}
}

static int hgs_tlv_mac_read_cb(void *priv, const char *id, int index,
			       unsigned int offset, void *buf,
			       size_t bytes)
{
	struct device *dev = priv;

	/* eth_addr_add() unconditionally touches ETH_ALEN bytes of @buf */
	if (bytes != ETH_ALEN) {
		dev_warn(dev, "Invalid MAC address cell size:%zu\n", bytes);
		return -EINVAL;
	}

	eth_addr_add(buf, index);

	return 0;
}

static nvmem_cell_post_process_t hgs_tlv_read_cb(enum hgs_tag tag)
{
	switch (tag) {
	case HGS_TAG_MAC_ADDRESS_ETH:
		return &hgs_tlv_mac_read_cb;
	default:
		return NULL;
	}
}

/*
 * Read the record header at @offset and remember the record as the latest
 * one of its tag. A tag is updated by appending a new record before the old
 * one is cleared, so after a power loss the last record holds the current
 * value.
 *
 * Return: the record length (> 0) so the caller can advance to the next
 * record, 0 once the end of the section is reached, or a negative errno.
 * -EAGAIN denotes a corrupt record header that the caller may retry.
 */
static int hgs_tlv_scan_one(struct device *dev, struct nvmem_device *nvmem,
			    u32 offset, struct list_head *recs)
{
	struct hgs_tlv_rec *rec;
	struct hgs_tlv tlv = { };
	enum hgs_tag tag;
	u16 len;
	int ret;

	ret = nvmem_device_read(nvmem, offset, sizeof(tlv), &tlv);
	if (ret < 0) {
		dev_warn(dev, "Error failed to read TLV at:%#x\n", offset);
		return ret;
	}

	tag = be16_to_cpu(tlv.tag);
	len = be16_to_cpu(tlv.length);

	/*
	 * Accept the end tag regardless of its CRC: the end record may never
	 * have been written, e.g. due to a power loss during an update, and
	 * erased storage reads back as 0xff.
	 */
	if (tag == HGS_TAG_END) {
		dev_dbg(dev, "TLV end found at offset:%#x\n", offset);
		return 0;
	}

	if (!hgs_tlv_crc_is_valid(&tlv)) {
		dev_warn(dev, "Error bad TLV CRC-8 detected\n");
		return -EAGAIN;
	}

	/* A zero length can't advance the walk, treat it as end of section */
	if (!len) {
		dev_dbg(dev, "TLV zero length found at offset:%#x\n", offset);
		return 0;
	}

	/*
	 * The CRC-8 only covers the header and is too weak to rule out a
	 * corrupt length field. The caller uses @len to advance @offset, so
	 * reject anything that cannot describe a complete record.
	 */
	if (len < sizeof(tlv)) {
		dev_warn(dev, "Invalid TLV length:%u at offset:%#x\n",
			 len, offset);
		return -EINVAL;
	}

	if (tag == HGS_TAG_EMPTY_RECORD) {
		dev_dbg(dev, "Skip empty TLV entry at offset:%#x\n", offset);
		return len;
	}

	if (!hgs_tlv_cell_name(tag)) {
		dev_dbg(dev, "Ignore and skip unknown tag:%u\n", tag);
		return len;
	}

	rec = hgs_tlv_find_rec(tag, recs);
	if (rec) {
		dev_dbg(dev, "TLV tag:%u at offset:%#x supersedes offset:%#x\n",
			tag, offset, rec->offset);
	} else {
		rec = kzalloc(sizeof(*rec), GFP_KERNEL);
		if (!rec)
			return -ENOMEM;

		rec->tag = tag;
		list_add_tail(&rec->entry, recs);
	}

	rec->offset = offset;
	rec->len = len;

	return len;
}

/*
 * Collect the latest record of every known tag in a section.
 *
 * Return: 0 if the section was walked up to its end, a negative errno
 * otherwise.
 */
static int hgs_tlv_scan_section(struct nvmem_layout *layout, u32 offset,
				enum hgs_storage_section section,
				struct list_head *recs)
{
	struct nvmem_device *nvmem = layout->nvmem;
	struct device *dev = &layout->dev;
	size_t nvmem_sz;
	unsigned int try;
	int ret;

	/* A corrupt header must not send the walker outside the device */
	nvmem_sz = nvmem_dev_size(nvmem);
	if (offset < sizeof(struct hgs_tlv_hdr) || offset > nvmem_sz ||
	    nvmem_sz - offset < sizeof(struct hgs_tlv)) {
		dev_err(dev, "Invalid %s-section offset:%#x\n",
			hgs_section_to_string(section), offset);
		return -EINVAL;
	}

	do {
		/*
		 * The communication channel may be flaky, so retry a record
		 * a few times before aborting the whole section.
		 */
		for (try = 0; try < HGS_TLV_MAX_TRIES; try++) {
			ret = hgs_tlv_scan_one(dev, nvmem, offset, recs);
			if (ret != -EAGAIN)
				break;
		}

		if (ret < 0) {
			dev_warn(dev, "Can't process TLVs any further, ignore %s-section\n",
				 hgs_section_to_string(section));
			return ret;
		}

		offset += ret;
	} while (ret);

	return 0;
}

/* Expose @rec as nvmem cell. Return: 0 if handled, a negative errno on error */
static int hgs_tlv_add_cell(struct device *dev, struct nvmem_device *nvmem,
			    struct device_node *layout_np,
			    const struct hgs_tlv_rec *rec)
{
	struct nvmem_cell_info cell = { };
	unsigned int try;
	int ret;

	cell.name = hgs_tlv_cell_name(rec->tag);

	if (rec->len < HGS_TLV_MIN_LEN) {
		dev_dbg(dev, "Skip nvmem-cell:%s without data\n", cell.name);
		return 0;
	}

	/* The communication channel may be flaky, so retry reading the data */
	for (try = 0; try < HGS_TLV_MAX_TRIES; try++) {
		ret = hgs_data_crc_is_valid(dev, nvmem,
					    rec->offset + sizeof(struct hgs_tlv),
					    rec->len - sizeof(struct hgs_tlv));
		if (!ret)
			break;
	}

	/* An older record would be outdated, so don't fall back to it */
	if (ret == -EBADMSG) {
		dev_warn(dev, "Error bad TLV CRC-16 detected, skip nvmem-cell:%s\n",
			 cell.name);
		return 0;
	}
	if (ret)
		return ret;

	cell.offset = rec->offset + sizeof(struct hgs_tlv);
	cell.bytes = rec->len - sizeof(struct hgs_tlv) - HGS_TLV_DATA_CRC_SZ;
	cell.priv = dev;
	cell.read_post_process = hgs_tlv_read_cb(rec->tag);

	if (rec->tag == HGS_TAG_MAC_ADDRESS_ETH && cell.bytes != ETH_ALEN) {
		dev_warn(dev, "Skip MAC address cell with invalid size:%u\n",
			 cell.bytes);
		return 0;
	}

	cell.np = of_get_child_by_name(layout_np, cell.name);

	/* On success nvmem_add_one_cell() takes over the cell.np reference */
	ret = nvmem_add_one_cell(nvmem, &cell);
	if (ret) {
		dev_err(dev, "Error failed to add nvmem-cell:%s\n", cell.name);
		of_node_put(cell.np);
	}

	return ret;
}

static bool hgs_tlv_hdr_is_valid(struct device *dev, struct hgs_tlv_hdr *hdr)
{
	unsigned int magic;
	unsigned int rev;

	magic = FIELD_GET(HGS_TLV_HDR_ID_MASK, be32_to_cpu(hdr->magic));
	if (magic != HGS_TLV_HDR_ID) {
		dev_err(dev, "Invalid header\n");
		return false;
	}

	rev = FIELD_GET(HGS_TLV_HDR_ID_VER_MASK, be32_to_cpu(hdr->magic));
	if (rev != 1) {
		dev_err(dev, "Only Rev.1 version supported\n");
		return false;
	}

	return true;
}

static int hgs_tlv_parse_table(struct nvmem_layout *layout)
{
	struct nvmem_device *nvmem = layout->nvmem;
	struct device *dev = &layout->dev;
	struct device_node *layout_np;
	struct hgs_tlv_rec *rec, *tmp;
	u32 main_sec, backup_sec;
	struct hgs_tlv_hdr hdr;
	LIST_HEAD(backup_recs);
	LIST_HEAD(main_recs);
	int ret;

	ret = nvmem_device_read(nvmem, 0, sizeof(hdr), &hdr);
	if (ret < 0)
		return ret;

	if (!hgs_tlv_hdr_is_valid(dev, &hdr))
		return -EINVAL;

	main_sec = be32_to_cpu(hdr.main_sec);
	backup_sec = be32_to_cpu(hdr.backup_sec);

	/*
	 * The latest record of a tag is only known once a section was walked
	 * to its end, so don't use a section that can't be.
	 */
	if (hgs_tlv_scan_section(layout, main_sec, HGS_MAIN_SECTION, &main_recs))
		hgs_tlv_free_recs(&main_recs);

	if (!backup_sec)
		dev_warn(dev, "No backup section found\n");
	else if (hgs_tlv_scan_section(layout, backup_sec, HGS_BACKUP_SECTION,
				      &backup_recs))
		hgs_tlv_free_recs(&backup_recs);

	layout_np = of_nvmem_layout_get_container(nvmem);
	if (!layout_np) {
		dev_warn(dev, "Error no nvmem-layout DT container found\n");
		goto out;
	}

	/* A tag that failed is left to the backup section */
	list_for_each_entry_safe(rec, tmp, &main_recs, entry) {
		if (hgs_tlv_add_cell(dev, nvmem, layout_np, rec)) {
			list_del(&rec->entry);
			kfree(rec);
		}
	}

	/* The backup section is only used for tags missing from main */
	list_for_each_entry(rec, &backup_recs, entry) {
		if (hgs_tlv_find_rec(rec->tag, &main_recs)) {
			dev_dbg(dev, "Skip adding nvmem-cell:%s from backup copy\n",
				hgs_tlv_cell_name(rec->tag));
			continue;
		}

		hgs_tlv_add_cell(dev, nvmem, layout_np, rec);
	}

	of_node_put(layout_np);
out:
	hgs_tlv_free_recs(&backup_recs);
	hgs_tlv_free_recs(&main_recs);

	return 0;
}

static int hgs_tlv_probe(struct nvmem_layout *layout)
{
	crc8_populate_msb(hgs_tlv_crc8_table, HGS_TLV_CRC8_POLY);

	layout->add_cells = hgs_tlv_parse_table;

	return nvmem_layout_register(layout);
}

static void hgs_tlv_remove(struct nvmem_layout *layout)
{
	nvmem_layout_unregister(layout);
}

static const struct of_device_id hgs_tlv_of_match_table[] = {
	{ .compatible = "hgs,tlv-layout", },
	{ },
};
MODULE_DEVICE_TABLE(of, hgs_tlv_of_match_table);

static struct nvmem_layout_driver hgs_tlv_layout = {
	.driver = {
		.name = "hgs-tlv-layout",
		.of_match_table = hgs_tlv_of_match_table,
	},
	.probe = hgs_tlv_probe,
	.remove = hgs_tlv_remove,
};
module_nvmem_layout_driver(hgs_tlv_layout);

MODULE_AUTHOR("Marco Felsch <m.felsch@pengutronix.de>");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NVMEM layout driver Hexagon Geosystems TLV format");
