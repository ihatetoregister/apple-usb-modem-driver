// SPDX-License-Identifier: GPL-2.0
/*
 * apple_usb_modem.c - Apple USB Modem (MA034Z/A), Motorola SM56 based
 *
 * The device (USB ID 05ac:1401) is a controllerless software modem: the
 * modem control processor understands AT commands, but the data pump runs
 * on the host. The hardware exposes:
 *
 *   interface 0: comm/status (vendor specific CDC-like, class 02/03/00)
 *     - interrupt IN endpoint, notifications and status from the device
 *   interface 1: vendor specific data (class ff/02/ff), no endpoints
 *   interfaces 2-4: USB audio, isochronous IN/OUT carrying raw line audio
 *   interface 5: application specific
 *
 * There are no bulk endpoints, so a serial passthrough (ttyUSB style) is
 * not possible. This driver binds the command/status interface and makes
 * the interrupt-in byte stream available to userspace through a misc
 * character device, along with an ioctl for issuing raw vendor control
 * requests. That provides the instrumentation needed to reverse engineer
 * the command protocol; it is not yet a fully functional modem driver.
 *
 * Only a single modem is supported. Plugging in a second one fails probe
 * with -EBUSY.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/kfifo.h>
#include <linux/uaccess.h>
#include <linux/usb.h>
#include <linux/miscdevice.h>

#define APPLE_MODEM_VID			0x05ac
#define APPLE_MODEM_PID			0x1401

#define APPLE_MODEM_NAME		"apple_modem"
#define APPLE_MODEM_FIFO_SIZE		8192
#define APPLE_MODEM_CTRL_MAX		512
#define APPLE_MODEM_CTRL_TIMEOUT	1000

static bool debug;
module_param(debug, bool, 0644);
MODULE_PARM_DESC(debug, "log interrupt-in notifications and control transfers");

/*
 * Raw vendor control request, issued through MODEM_CTRL_IOC. For requests
 * with a host-to-device direction, "data" carries the payload to send. For
 * device-to-host requests, "data" receives the reply and is returned to the
 * caller. "length" is the payload length in bytes, at most
 * APPLE_MODEM_CTRL_MAX.
 */
struct apple_modem_ctrl {
	__u8 bRequestType;
	__u8 bRequest;
	__u16 wValue;
	__u16 wIndex;
	__u16 length;
	__u8 data[APPLE_MODEM_CTRL_MAX];
};

#define APPLE_MODEM_CTRL_IOC \
	_IOWR('M', 0x01, struct apple_modem_ctrl)

struct apple_modem {
	struct usb_device	*udev;
	struct usb_interface	*intf;
	struct urb		*int_urb;
	unsigned char		*int_buf;
	unsigned int		int_buf_size;
	struct kfifo		fifo;
	spinlock_t		fifo_lock;
	wait_queue_head_t	read_wait;
	bool			running;
};

static struct apple_modem	*g_modem;
static DEFINE_MUTEX(g_modem_lock);

static void apple_modem_int_in_callback(struct urb *urb)
{
	struct apple_modem *modem = urb->context;
	unsigned long flags;
	int status = urb->status;
	int retval;

	switch (status) {
	case 0:
		break;
	case -EOVERFLOW:
		pr_warn_ratelimited("interrupt-in overflow\n");
		break;
	case -ECONNRESET:
	case -ENOENT:
	case -ESHUTDOWN:
		return;
	default:
		pr_warn_ratelimited("interrupt-in failed: %d\n", status);
		break;
	}

	if (status == 0 && urb->actual_length > 0) {
		if (debug)
			print_hex_dump_bytes("int-in: ", DUMP_PREFIX_OFFSET,
					     urb->transfer_buffer,
					     urb->actual_length);

		spin_lock_irqsave(&modem->fifo_lock, flags);
		kfifo_in(&modem->fifo, urb->transfer_buffer,
			 urb->actual_length);
		spin_unlock_irqrestore(&modem->fifo_lock, flags);
		wake_up_interruptible(&modem->read_wait);
	}

	retval = usb_submit_urb(urb, GFP_ATOMIC);
	if (retval && retval != -EPERM)
		pr_warn_ratelimited("interrupt-in resubmit failed: %d\n",
				    retval);
}

static int apple_modem_open(struct inode *inode, struct file *file)
{
	struct apple_modem *modem;

	mutex_lock(&g_modem_lock);
	modem = g_modem;
	if (!modem || !modem->running) {
		mutex_unlock(&g_modem_lock);
		return -ENODEV;
	}
	mutex_unlock(&g_modem_lock);

	file->private_data = modem;
	return stream_open(inode, file);
}

static int apple_modem_release(struct inode *inode, struct file *file)
{
	file->private_data = NULL;
	return 0;
}

static ssize_t apple_modem_read(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	struct apple_modem *modem = file->private_data;
	unsigned char tmp[APPLE_MODEM_CTRL_MAX];
	unsigned int copied;
	unsigned long flags;
	DEFINE_WAIT(wait);

	if (count == 0)
		return 0;

	while (1) {
		prepare_to_wait(&modem->read_wait, &wait,
				TASK_INTERRUPTIBLE);

		spin_lock_irqsave(&modem->fifo_lock, flags);
		copied = kfifo_out(&modem->fifo, tmp,
				   min_t(size_t, count, sizeof(tmp)));
		spin_unlock_irqrestore(&modem->fifo_lock, flags);

		if (copied)
			break;

		if (!modem->running) {
			finish_wait(&modem->read_wait, &wait);
			return 0;
		}

		if (file->f_flags & O_NONBLOCK) {
			finish_wait(&modem->read_wait, &wait);
			return -EAGAIN;
		}

		if (signal_pending(current)) {
			finish_wait(&modem->read_wait, &wait);
			return -ERESTARTSYS;
		}

		schedule();
	}

	finish_wait(&modem->read_wait, &wait);

	if (copy_to_user(buf, tmp, copied))
		return -EFAULT;

	return copied;
}

static __poll_t apple_modem_poll(struct file *file, poll_table *wait)
{
	struct apple_modem *modem = file->private_data;
	__poll_t mask = 0;
	unsigned long flags;

	poll_wait(file, &modem->read_wait, wait);

	spin_lock_irqsave(&modem->fifo_lock, flags);
	if (!kfifo_is_empty(&modem->fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!modem->running)
		mask |= EPOLLHUP;
	spin_unlock_irqrestore(&modem->fifo_lock, flags);

	return mask;
}

static long apple_modem_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct apple_modem *modem = file->private_data;
	struct apple_modem_ctrl ctrl;
	unsigned int pipe;
	int ret;

	if (cmd != APPLE_MODEM_CTRL_IOC)
		return -ENOTTY;

	if (!modem->running)
		return -ENODEV;

	if (copy_from_user(&ctrl, (void __user *)arg, sizeof(ctrl)))
		return -EFAULT;

	if (ctrl.length > APPLE_MODEM_CTRL_MAX)
		return -EINVAL;

	if (ctrl.bRequestType & USB_DIR_IN)
		pipe = usb_rcvctrlpipe(modem->udev, 0);
	else
		pipe = usb_sndctrlpipe(modem->udev, 0);

	ret = usb_control_msg(modem->udev, pipe, ctrl.bRequest,
			      ctrl.bRequestType, ctrl.wValue, ctrl.wIndex,
			      ctrl.data, ctrl.length,
			      APPLE_MODEM_CTRL_TIMEOUT);
	if (ret < 0) {
		if (debug)
			pr_debug("ctrl %02x %02x failed: %d\n",
				 ctrl.bRequestType, ctrl.bRequest, ret);
		return ret;
	}

	ctrl.length = ret;
	if (copy_to_user((void __user *)arg, &ctrl, sizeof(ctrl)))
		return -EFAULT;

	return 0;
}

static const struct file_operations apple_modem_fops = {
	.owner		= THIS_MODULE,
	.open		= apple_modem_open,
	.release	= apple_modem_release,
	.read		= apple_modem_read,
	.poll		= apple_modem_poll,
	.unlocked_ioctl	= apple_modem_ioctl,
};

static struct miscdevice apple_modem_misc = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= APPLE_MODEM_NAME,
	.fops		= &apple_modem_fops,
	.mode		= 0660,
};

static int apple_modem_probe(struct usb_interface *intf,
			     const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_host_endpoint *int_ep;
	struct apple_modem *modem;
	int ret;

	mutex_lock(&g_modem_lock);
	if (g_modem) {
		mutex_unlock(&g_modem_lock);
		return -EBUSY;
	}
	mutex_unlock(&g_modem_lock);

	if (intf->cur_altsetting->desc.bInterfaceNumber != 0 ||
	    intf->num_altsetting != 1 ||
	    intf->cur_altsetting->desc.bNumEndpoints != 1)
		return -ENODEV;

	int_ep = &intf->cur_altsetting->endpoint[0];
	if (!usb_endpoint_is_int_in(&int_ep->desc))
		return -ENODEV;

	modem = kzalloc(sizeof(*modem), GFP_KERNEL);
	if (!modem)
		return -ENOMEM;

	modem->udev = usb_get_dev(udev);
	modem->intf = intf;
	modem->int_buf_size = usb_endpoint_maxp(&int_ep->desc);
	modem->running = true;
	spin_lock_init(&modem->fifo_lock);
	init_waitqueue_head(&modem->read_wait);

	ret = kfifo_alloc(&modem->fifo, APPLE_MODEM_FIFO_SIZE, GFP_KERNEL);
	if (ret)
		goto err_put_dev;

	modem->int_buf = kmalloc(modem->int_buf_size, GFP_KERNEL);
	if (!modem->int_buf) {
		ret = -ENOMEM;
		goto err_free_fifo;
	}

	modem->int_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!modem->int_urb) {
		ret = -ENOMEM;
		goto err_free_buf;
	}

	usb_fill_int_urb(modem->int_urb, udev,
			 usb_rcvintpipe(udev, int_ep->desc.bEndpointAddress),
			 modem->int_buf, modem->int_buf_size,
			 apple_modem_int_in_callback, modem,
			 int_ep->desc.bInterval);

	usb_set_intfdata(intf, modem);

	ret = misc_register(&apple_modem_misc);
	if (ret) {
		pr_err("failed to register /dev/%s: %d\n",
		       APPLE_MODEM_NAME, ret);
		goto err_free_urb;
	}

	ret = usb_submit_urb(modem->int_urb, GFP_KERNEL);
	if (ret)
		goto err_deregister;

	mutex_lock(&g_modem_lock);
	g_modem = modem;
	mutex_unlock(&g_modem_lock);

	dev_info(&intf->dev,
		 "Apple USB Modem bound, notifications on /dev/%s\n",
		 APPLE_MODEM_NAME);

	return 0;

err_deregister:
	misc_deregister(&apple_modem_misc);
err_free_urb:
	usb_set_intfdata(intf, NULL);
	usb_free_urb(modem->int_urb);
err_free_buf:
	kfree(modem->int_buf);
err_free_fifo:
	kfifo_free(&modem->fifo);
err_put_dev:
	usb_put_dev(modem->udev);
	kfree(modem);
	return ret;
}

static void apple_modem_disconnect(struct usb_interface *intf)
{
	struct apple_modem *modem = usb_get_intfdata(intf);

	if (!modem)
		return;

	mutex_lock(&g_modem_lock);
	if (g_modem == modem)
		g_modem = NULL;
	mutex_unlock(&g_modem_lock);

	modem->running = false;
	usb_kill_urb(modem->int_urb);
	wake_up_interruptible(&modem->read_wait);

	misc_deregister(&apple_modem_misc);
	usb_set_intfdata(intf, NULL);
	usb_free_urb(modem->int_urb);
	kfree(modem->int_buf);
	kfifo_free(&modem->fifo);
	usb_put_dev(modem->udev);
	kfree(modem);

	pr_info("Apple USB Modem removed\n");
}

static const struct usb_device_id apple_modem_ids[] = {
	{ USB_DEVICE(APPLE_MODEM_VID, APPLE_MODEM_PID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, apple_modem_ids);

static struct usb_driver apple_modem_driver = {
	.name		= KBUILD_MODNAME,
	.probe		= apple_modem_probe,
	.disconnect	= apple_modem_disconnect,
	.id_table	= apple_modem_ids,
};

module_usb_driver(apple_modem_driver);

MODULE_DESCRIPTION("Apple USB Modem (MA034, 05ac:1401) command/status driver");
MODULE_AUTHOR("apple-usb-modem-driver contributors");
MODULE_LICENSE("GPL v2");
