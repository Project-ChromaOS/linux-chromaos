// SPDX-License-Identifier: GPL-2.0-only
/*
 * IIO interface for a locally attached Qualcomm Sensor Core.
 * A privileged QRTR client handles sensor discovery and protobuf decoding.
 * Publish a device only after the client supplies its first measurement.
 */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/kfifo_buf.h>
#include <linux/iio/sysfs.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

enum ssc_kind {
	SSC_ACCEL,
	SSC_GYRO,
	SSC_MAG,
	SSC_LIGHT,
	SSC_COUNT
};

/* Native-endian. Micro m/s^2, micro rad/s, nT or lux respectively. */
struct ssc_sample {
	u32 kind;
	s32 value[3];
};

struct ssc_scan {
	s32 raw[3];
	s32 padding;
	s64 timestamp;
};

struct ssc_device {
	enum ssc_kind kind;
	u32 range;
	u32 rate;
	u32 timeout_us;
	u64 buffered;
	unsigned long requested_until;
	unsigned long fresh_until;
	wait_queue_head_t wait;
	s32 raw[3];
	s64 next_ns;
};

static DEFINE_MUTEX(ssc_lock);
static struct iio_dev *sensors[SSC_COUNT];
static struct miscdevice ssc_misc;
static bool ssc_busy;

#define SSC_DATA(_type, _mod, _idx) {				\
	.type = _type,						\
	.modified = !!(_mod),					\
	.channel2 = _mod,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SCALE) |	\
				   BIT(IIO_CHAN_INFO_SAMP_FREQ),\
	.info_mask_shared_by_all_available =			\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),			\
	.scan_index = _idx,					\
	.scan_type = { .sign = 's', .realbits = 32,		\
		       .storagebits = 32, .endianness = IIO_CPU },\
}

#define SSC_VECTOR(_type) {					\
	SSC_DATA(_type, IIO_MOD_X, 0),				\
	SSC_DATA(_type, IIO_MOD_Y, 1),				\
	SSC_DATA(_type, IIO_MOD_Z, 2),				\
	IIO_CHAN_SOFT_TIMESTAMP(3),				\
}

static const struct iio_chan_spec ssc_channels[SSC_COUNT][4] = {
	[SSC_ACCEL] = SSC_VECTOR(IIO_ACCEL),
	[SSC_GYRO] = SSC_VECTOR(IIO_ANGL_VEL),
	[SSC_MAG] = SSC_VECTOR(IIO_MAGN),
	[SSC_LIGHT] = { SSC_DATA(IIO_LIGHT, IIO_NO_MOD, 0), IIO_CHAN_SOFT_TIMESTAMP(1) }
};

static const char * const ssc_names[SSC_COUNT] = {
	"accel_3d", "gyro_3d", "magn_3d", "als"
};

static const unsigned long ssc_vectors[] = { GENMASK(2, 0), 0 };
static const unsigned long ssc_scalar[] = { BIT(0), 0 };

static int ssc_read_raw(struct iio_dev *indio, const struct iio_chan_spec *chan,
			int *val, int *val2, long mask)
{
	struct ssc_device *sensor = iio_priv(indio);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		/* Keep status reads non-blocking while powerd owns the stream. */
		if (sensor->kind == SSC_LIGHT && iio_buffer_enabled(indio)) {
			if (time_after_eq(jiffies, READ_ONCE(sensor->fresh_until)))
				return -EAGAIN;
			*val = READ_ONCE(sensor->raw[0]);
			return IIO_VAL_INT;
		}
		/* A direct read may wake a stream that has no buffer consumer. */
		WRITE_ONCE(sensor->requested_until, jiffies + 2 * HZ);
		if (!wait_event_timeout(sensor->wait,
				       time_before(jiffies, READ_ONCE(sensor->fresh_until)),
				       2 * HZ))
			return -EAGAIN;
		*val = READ_ONCE(sensor->raw[chan->scan_index]);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		switch (sensor->kind) {
		case SSC_ACCEL:
			*val2 = DIV_ROUND_CLOSEST_ULL((u64)READ_ONCE(sensor->range) *
						       9806650000ULL, 32768);
			return IIO_VAL_INT_PLUS_NANO;
		case SSC_GYRO:
			*val2 = 1;
			return IIO_VAL_INT_PLUS_MICRO;
		case SSC_MAG:
			*val2 = 10;
			return IIO_VAL_INT_PLUS_MICRO;
		default:
			*val = 1;
			return IIO_VAL_INT;
		}
	case IIO_CHAN_INFO_SAMP_FREQ:
		*val = READ_ONCE(sensor->rate);
		*val2 = *val % 1000 * 1000;
		*val /= 1000;
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
}

static int ssc_write_raw(struct iio_dev *indio, const struct iio_chan_spec *chan,
			 int val, int val2, long mask)
{
	struct ssc_device *sensor = iio_priv(indio);
	int max_rate = sensor->kind == SSC_LIGHT ? 5 : 25;

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		/* mems_setup specifies the accelerometer full-scale range in g. */
		if (sensor->kind != SSC_ACCEL || val2 ||
		    (val != 2 && val != 4 && val != 8 && val != 16))
			return -EINVAL;
		WRITE_ONCE(sensor->range, val);
		return 0;
	case IIO_CHAN_INFO_SAMP_FREQ:
		if (val < 0 || val > max_rate || val2 < 0 || val2 >= USEC_PER_SEC ||
		    (val == max_rate && val2))
			return -EINVAL;
		WRITE_ONCE(sensor->rate, val * 1000 + DIV_ROUND_UP(val2, 1000));
		return 0;
	default:
		return -EINVAL;
	}
}

static int ssc_read_avail(struct iio_dev *indio, const struct iio_chan_spec *chan,
			  const int **vals, int *type, int *len, long mask)
{
	static const int rates[] = { 1, 5, 10, 20, 25 };
	struct ssc_device *sensor = iio_priv(indio);

	if (mask != IIO_CHAN_INFO_SAMP_FREQ)
		return -EINVAL;
	*vals = rates;
	*type = IIO_VAL_INT;
	*len = sensor->kind == SSC_LIGHT ? 2 : ARRAY_SIZE(rates);
	return IIO_AVAIL_LIST;
}

static ssize_t buffered_samples_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct ssc_device *sensor = iio_priv(dev_to_iio_dev(dev));

	return sysfs_emit(buf, "%llu\n", READ_ONCE(sensor->buffered));
}

static IIO_DEVICE_ATTR_RO(buffered_samples, 0);
static IIO_CONST_ATTR(location, "lid");
/* The keyboard is below the panel's left edge. Map SSC +X to display +Y. */
static IIO_CONST_ATTR(in_accel_mount_matrix, "0, -1, 0; 1, 0, 0; 0, 0, 1");

static struct attribute *ssc_attrs[] = {
	&iio_const_attr_location.dev_attr.attr,
	&iio_dev_attr_buffered_samples.dev_attr.attr,
	&iio_const_attr_in_accel_mount_matrix.dev_attr.attr,
	NULL
};

static umode_t ssc_visible(struct kobject *kobj, struct attribute *attr, int index)
{
	struct ssc_device *sensor = iio_priv(dev_to_iio_dev(kobj_to_dev(kobj)));

	if (attr == &iio_const_attr_in_accel_mount_matrix.dev_attr.attr &&
	    sensor->kind != SSC_ACCEL)
		return 0;
	return attr->mode;
}

static const struct attribute_group ssc_attr_group = {
	.attrs = ssc_attrs,
	.is_visible = ssc_visible,
};

static const struct iio_info ssc_info = {
	.attrs = &ssc_attr_group,
	.read_raw = ssc_read_raw,
	.write_raw = ssc_write_raw,
	.read_avail = ssc_read_avail,
};

static ssize_t hwfifo_timeout_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ssc_device *sensor = iio_priv(dev_to_iio_dev(dev));
	u32 us = READ_ONCE(sensor->timeout_us);

	return sysfs_emit(buf, "%lu.%06lu\n", us / USEC_PER_SEC, us % USEC_PER_SEC);
}

static ssize_t hwfifo_timeout_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct ssc_device *sensor = iio_priv(dev_to_iio_dev(dev));
	int whole, micro, ret;

	ret = iio_str_to_fixpoint(buf, 100000, &whole, &micro);
	if (ret || whole < 0 || whole > 60 || micro < 0)
		return -EINVAL;
	/* A single-sample SSC report always meets the requested maximum delay. */
	WRITE_ONCE(sensor->timeout_us, whole * USEC_PER_SEC + micro);
	return len;
}

static ssize_t hwfifo_watermark_max_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static IIO_DEVICE_ATTR_RW(hwfifo_timeout, 0);
static IIO_DEVICE_ATTR_RO(hwfifo_watermark_max, 0);

static const struct iio_dev_attr *ssc_buffer_attrs[] = {
	&iio_dev_attr_hwfifo_timeout,
	&iio_dev_attr_hwfifo_watermark_max,
	NULL
};

static int ssc_register(enum ssc_kind kind)
{
	struct device *dev = ssc_misc.this_device;
	struct iio_dev *indio;
	struct ssc_device *sensor;
	int ret;

	if (!devres_open_group(dev, &sensors[kind], GFP_KERNEL))
		return -ENOMEM;
	indio = devm_iio_device_alloc(dev, sizeof(*sensor));
	if (!indio) {
		ret = -ENOMEM;
		goto fail;
	}
	sensor = iio_priv(indio);
	sensor->kind = kind;
	sensor->range = 4;
	sensor->requested_until = jiffies;
	sensor->fresh_until = jiffies;
	init_waitqueue_head(&sensor->wait);
	indio->name = ssc_names[kind];
	indio->info = &ssc_info;
	indio->channels = ssc_channels[kind];
	indio->num_channels = kind == SSC_LIGHT ? 2 : 4;
	indio->available_scan_masks = kind == SSC_LIGHT ? ssc_scalar : ssc_vectors;
	indio->modes = INDIO_DIRECT_MODE;
	ret = devm_iio_kfifo_buffer_setup_ext(dev, indio, NULL, ssc_buffer_attrs);
	if (ret)
		goto fail;
	ret = devm_iio_device_register(dev, indio);
	if (ret)
		goto fail;

	devres_close_group(dev, &sensors[kind]);
	sensors[kind] = indio;
	return 0;
fail:
	devres_release_group(dev, &sensors[kind]);
	return ret;
}

static int ssc_open(struct inode *inode, struct file *file)
{
	guard(mutex)(&ssc_lock);
	if (ssc_busy)
		return -EBUSY;
	ssc_busy = true;
	return nonseekable_open(inode, file);
}

static int ssc_release(struct inode *inode, struct file *file)
{
	/* Keep subscriptions and IIO IDs across a short ADSP/service restart. */
	guard(mutex)(&ssc_lock);
	ssc_busy = false;
	return 0;
}

/* Return the native-endian mask of streams currently requested by IIO. */
static ssize_t ssc_read(struct file *file, char __user *buf, size_t len, loff_t *offset)
{
	u32 mask = 0;
	int i;

	if (len != sizeof(mask))
		return -EINVAL;
	guard(mutex)(&ssc_lock);
	for (i = 0; i < SSC_COUNT; i++) {
		struct ssc_device *sensor;

		if (!sensors[i])
			continue;
		sensor = iio_priv(sensors[i]);
		if ((READ_ONCE(sensor->rate) && iio_buffer_enabled(sensors[i])) ||
		    time_before(jiffies, READ_ONCE(sensor->requested_until)))
			mask |= BIT(i);
	}
	return copy_to_user(buf, &mask, sizeof(mask)) ? -EFAULT : sizeof(mask);
}

static ssize_t ssc_write(struct file *file, const char __user *buf,
			 size_t len, loff_t *offset)
{
	struct ssc_scan scan = {};
	struct ssc_sample sample;
	struct iio_dev *indio;
	struct ssc_device *sensor;
	s64 now, period;
	u32 rate, range;
	int i, ret;

	if (len != sizeof(sample))
		return -EINVAL;
	if (copy_from_user(&sample, buf, len))
		return -EFAULT;
	if (sample.kind >= SSC_COUNT)
		return -EINVAL;

	guard(mutex)(&ssc_lock);
	if (!sensors[sample.kind]) {
		ret = ssc_register(sample.kind);
		if (ret)
			return ret;
	}

	indio = sensors[sample.kind];
	sensor = iio_priv(indio);
	range = READ_ONCE(sensor->range);
	for (i = 0; i < indio->num_channels - 1; i++) {
		s32 val = sample.value[i];

		if (sample.kind == SSC_ACCEL)
			val = div_s64((s64)val * 32768, range * 9806650);
		WRITE_ONCE(sensor->raw[i], val);
		scan.raw[i] = val;
	}
	WRITE_ONCE(sensor->fresh_until, jiffies + HZ / 2);
	wake_up(&sensor->wait);
	rate = READ_ONCE(sensor->rate);
	if (!rate || !iio_buffer_enabled(indio)) {
		sensor->next_ns = 0;
		return len;
	}
	now = iio_get_time_ns(indio);
	period = div_s64(1000LL * NSEC_PER_SEC, rate);
	if (sensor->next_ns > now && sensor->next_ns - now <= period)
		return len;
	if (sensor->next_ns <= now - period || sensor->next_ns > now)
		sensor->next_ns = now;
	sensor->next_ns += period;

	ret = iio_push_to_buffers_with_ts(indio, &scan, sizeof(scan), now);
	if (ret < 0)
		return ret;
	WRITE_ONCE(sensor->buffered, sensor->buffered + 1);
	return len;
}

static const struct file_operations ssc_fops = {
	.owner = THIS_MODULE,
	.open = ssc_open,
	.release = ssc_release,
	.read = ssc_read,
	.write = ssc_write,
};

static struct miscdevice ssc_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qcom-ssc",
	.fops = &ssc_fops,
	.mode = 0600,
};

static int __init ssc_init(void)
{
	if (!of_machine_is_compatible("samsung,gts7fewifi"))
		return -ENODEV;
	return misc_register(&ssc_misc);
}

static void __exit ssc_exit(void)
{
	int i;

	for (i = 0; i < SSC_COUNT; i++)
		if (sensors[i])
			devres_release_group(ssc_misc.this_device, &sensors[i]);
	misc_deregister(&ssc_misc);
}

module_init(ssc_init);
module_exit(ssc_exit);

MODULE_DESCRIPTION("Qualcomm SSC sample bridge for SM-T733");
MODULE_LICENSE("GPL");
