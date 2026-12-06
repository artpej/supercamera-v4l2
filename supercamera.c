// SPDX-License-Identifier: GPL-2.0
/*
 * V4L2 driver for the "Geek szitman supercamera" USB endoscope
 * (0329:2022 and 2ce3:3828, "USeePlus" protocol).
 *
 * Protocol, as documented by https://github.com/hbens/geek-szitman-supercamera:
 *  - interface 0: bulk EP2 OUT carries a magic init command
 *  - interface 1, alt 1: bulk EP1 OUT (start command) and EP1 IN (video)
 *  - each IN transfer is one packet:
 *      AA BB <cam id:u8> <len:le16>               (5 bytes, len excludes it;
 *                                                  magic is u16 0xBBAA, LE)
 *      <frame id:u8> <cam num:u8> <flags:u8> <gsensor:le32>   (7 bytes)
 *      <JPEG data>
 *    A change of frame id marks the end of the previous JPEG.
 *    flags bit 1 = button pressed.
 */
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/input.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-event.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define SC_NAME		"supercamera"
#define SC_WIDTH	640
#define SC_HEIGHT	480
#define SC_IMAGE_SIZE	(512 * 1024)
#define SC_URB_COUNT	4
#define SC_URB_SIZE	1024
#define SC_HDR_USB	5
#define SC_HDR_CAM	7

#define SC_EP_VIDEO_IN	1	/* interface 1 alt 1 */
#define SC_EP_VIDEO_OUT	1
#define SC_EP_CMD_OUT	2	/* interface 0 */

static const u8 sc_init_cmd[] = { 0xFF, 0x55, 0xFF, 0x55, 0xEE, 0x10 };
static const u8 sc_start_cmd[] = { 0xBB, 0xAA, 5, 0, 0 };

struct sc_buf {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct sc_dev {
	struct usb_device *udev;
	struct usb_interface *intf0, *intf1;
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue vq;
	struct mutex lock;		/* ioctl + vb2 serialisation */
	struct input_dev *input;
	char phys[64];

	struct urb *urbs[SC_URB_COUNT];
	u8 *urb_buf[SC_URB_COUNT];
	dma_addr_t urb_dma[SC_URB_COUNT];

	spinlock_t qlock;		/* protects fields below */
	struct list_head bufs;
	struct sc_buf *cur;
	bool have_frame;
	bool button;
	u8 fid;
	size_t pos;
	u32 sequence;
	bool streaming;
};

static struct usb_driver sc_driver;

/* ---------- frame assembly (URB completion context) ---------- */

static void sc_finish_frame(struct sc_dev *sc)
{
	struct sc_buf *b = sc->cur;

	sc->cur = NULL;
	sc->have_frame = false;
	if (!b)
		return;

	/* drop partial frames (e.g. the first one, joined mid-way) */
	if (sc->pos < 4 ||
	    memcmp(vb2_plane_vaddr(&b->vb.vb2_buf, 0), "\xff\xd8", 2)) {
		list_add(&b->list, &sc->bufs);	/* reuse the buffer */
		return;
	}
	vb2_set_plane_payload(&b->vb.vb2_buf, 0, sc->pos);
	b->vb.vb2_buf.timestamp = ktime_get_ns();
	b->vb.sequence = sc->sequence++;
	b->vb.field = V4L2_FIELD_NONE;
	vb2_buffer_done(&b->vb.vb2_buf, VB2_BUF_STATE_DONE);
}

static void sc_handle_packet(struct sc_dev *sc, const u8 *d, unsigned int n)
{
	unsigned int len, plen;
	bool pressed;
	u8 fid, flags;
	unsigned long flg;

	if (n < SC_HDR_USB + SC_HDR_CAM || d[0] != 0xAA || d[1] != 0xBB)
		return;
	if (d[2] != 7 && d[2] != 11)
		return;
	len = get_unaligned_le16(d + 3);
	if (len < SC_HDR_CAM || SC_HDR_USB + len > n)
		return;

	fid = d[5];
	flags = d[7];
	plen = len - SC_HDR_CAM;
	d += SC_HDR_USB + SC_HDR_CAM;
	pressed = flags & 2;

	if (sc->input && pressed != sc->button) {
		sc->button = pressed;
		input_report_key(sc->input, KEY_CAMERA, pressed);
		input_sync(sc->input);
	}

	spin_lock_irqsave(&sc->qlock, flg);
	if (!sc->streaming)
		goto out;

	if (sc->have_frame && sc->fid != fid)
		sc_finish_frame(sc);

	if (!sc->have_frame) {
		/* first fragment of a new frame: only cam 0/1, no g-sensor */
		if (d[-SC_HDR_CAM + 1] >= 2 || (flags & 0xFD))
			goto out;
		sc->have_frame = true;
		sc->fid = fid;
		sc->pos = 0;
		sc->cur = list_first_entry_or_null(&sc->bufs, struct sc_buf,
						   list);
		if (sc->cur)
			list_del(&sc->cur->list);
	}

	if (sc->cur) {
		if (sc->pos + plen > SC_IMAGE_SIZE) {
			vb2_buffer_done(&sc->cur->vb.vb2_buf,
					VB2_BUF_STATE_ERROR);
			sc->cur = NULL;
		} else {
			memcpy(vb2_plane_vaddr(&sc->cur->vb.vb2_buf, 0) +
			       sc->pos, d, plen);
			sc->pos += plen;
		}
	}
out:
	spin_unlock_irqrestore(&sc->qlock, flg);
}

static void sc_urb_complete(struct urb *urb)
{
	struct sc_dev *sc = urb->context;
	int ret;

	switch (urb->status) {
	case 0:
		sc_handle_packet(sc, urb->transfer_buffer,
				 urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
	case -ENODEV:
		return;
	default:
		break;	/* transient error: just resubmit */
	}

	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -ENODEV)
		dev_err(&sc->udev->dev, "urb resubmit failed: %d\n", ret);
}

/* ---------- USB streaming control ---------- */

static int sc_send(struct sc_dev *sc, unsigned int ep, const u8 *data, int len)
{
	int ret, actual;
	u8 *buf = kmemdup(data, len, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;
	ret = usb_bulk_msg(sc->udev, usb_sndbulkpipe(sc->udev, ep), buf, len,
			   &actual, 1000);
	kfree(buf);
	return ret;
}

static void sc_free_urbs(struct sc_dev *sc)
{
	int i;

	for (i = 0; i < SC_URB_COUNT; i++) {
		if (sc->urbs[i]) {
			usb_kill_urb(sc->urbs[i]);
			usb_free_urb(sc->urbs[i]);
			sc->urbs[i] = NULL;
		}
		if (sc->urb_buf[i]) {
			usb_free_coherent(sc->udev, SC_URB_SIZE, sc->urb_buf[i],
					  sc->urb_dma[i]);
			sc->urb_buf[i] = NULL;
		}
	}
}

static int sc_start_usb(struct sc_dev *sc)
{
	int i, ret;

	ret = usb_set_interface(sc->udev, 1, 1);
	if (ret)
		return ret;
	/* the PoC clears halt on address 0x01 (the OUT endpoint) */
	usb_clear_halt(sc->udev, usb_sndbulkpipe(sc->udev, SC_EP_VIDEO_OUT));
	usb_clear_halt(sc->udev, usb_rcvbulkpipe(sc->udev, SC_EP_VIDEO_IN));

	ret = sc_send(sc, SC_EP_CMD_OUT, sc_init_cmd, sizeof(sc_init_cmd));
	if (ret)
		goto err;
	ret = sc_send(sc, SC_EP_VIDEO_OUT, sc_start_cmd, sizeof(sc_start_cmd));
	if (ret)
		goto err;

	for (i = 0; i < SC_URB_COUNT; i++) {
		struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);

		if (!urb) {
			ret = -ENOMEM;
			goto err;
		}
		sc->urbs[i] = urb;
		sc->urb_buf[i] = usb_alloc_coherent(sc->udev, SC_URB_SIZE,
						    GFP_KERNEL, &sc->urb_dma[i]);
		if (!sc->urb_buf[i]) {
			ret = -ENOMEM;
			goto err;
		}
		usb_fill_bulk_urb(urb, sc->udev,
				  usb_rcvbulkpipe(sc->udev, SC_EP_VIDEO_IN),
				  sc->urb_buf[i], SC_URB_SIZE,
				  sc_urb_complete, sc);
		urb->transfer_dma = sc->urb_dma[i];
		urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
	}
	for (i = 0; i < SC_URB_COUNT; i++) {
		ret = usb_submit_urb(sc->urbs[i], GFP_KERNEL);
		if (ret)
			goto err;
	}
	return 0;
err:
	sc_free_urbs(sc);
	usb_set_interface(sc->udev, 1, 0);
	return ret;
}

/* ---------- vb2 ---------- */

static void sc_return_buffers(struct sc_dev *sc, enum vb2_buffer_state state)
{
	struct sc_buf *b, *tmp;
	unsigned long flg;

	spin_lock_irqsave(&sc->qlock, flg);
	if (sc->cur) {
		vb2_buffer_done(&sc->cur->vb.vb2_buf, state);
		sc->cur = NULL;
	}
	sc->have_frame = false;
	list_for_each_entry_safe(b, tmp, &sc->bufs, list) {
		list_del(&b->list);
		vb2_buffer_done(&b->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&sc->qlock, flg);
}

static int sc_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			  unsigned int *nplanes, unsigned int sizes[],
			  struct device *alloc_devs[])
{
	if (*nplanes)
		return sizes[0] < SC_IMAGE_SIZE ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = SC_IMAGE_SIZE;
	return 0;
}

static int sc_buf_prepare(struct vb2_buffer *vb)
{
	if (vb2_plane_size(vb, 0) < SC_IMAGE_SIZE)
		return -EINVAL;
	return 0;
}

static void sc_buf_queue(struct vb2_buffer *vb)
{
	struct sc_dev *sc = vb2_get_drv_priv(vb->vb2_queue);
	struct sc_buf *b = container_of(to_vb2_v4l2_buffer(vb), struct sc_buf, vb);
	unsigned long flg;

	spin_lock_irqsave(&sc->qlock, flg);
	list_add_tail(&b->list, &sc->bufs);
	spin_unlock_irqrestore(&sc->qlock, flg);
}

static int sc_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct sc_dev *sc = vb2_get_drv_priv(vq);
	unsigned long flg;
	int ret;

	if (!sc->udev)
		return -ENODEV;
	sc->sequence = 0;
	sc->have_frame = false;
	spin_lock_irqsave(&sc->qlock, flg);
	sc->streaming = true;
	spin_unlock_irqrestore(&sc->qlock, flg);

	ret = sc_start_usb(sc);
	if (ret) {
		spin_lock_irqsave(&sc->qlock, flg);
		sc->streaming = false;
		spin_unlock_irqrestore(&sc->qlock, flg);
		sc_return_buffers(sc, VB2_BUF_STATE_QUEUED);
	}
	return ret;
}

static void sc_stop_streaming(struct vb2_queue *vq)
{
	struct sc_dev *sc = vb2_get_drv_priv(vq);
	unsigned long flg;

	spin_lock_irqsave(&sc->qlock, flg);
	sc->streaming = false;
	spin_unlock_irqrestore(&sc->qlock, flg);

	sc_free_urbs(sc);	/* kills URBs: no completion runs afterwards */
	if (sc->udev && sc->intf1)
		usb_set_interface(sc->udev, 1, 0);
	sc_return_buffers(sc, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops sc_vb2_ops = {
	.queue_setup		= sc_queue_setup,
	.buf_prepare		= sc_buf_prepare,
	.buf_queue		= sc_buf_queue,
	.start_streaming	= sc_start_streaming,
	.stop_streaming		= sc_stop_streaming,
	.wait_prepare		= vb2_ops_wait_prepare,
	.wait_finish		= vb2_ops_wait_finish,
};

/* ---------- V4L2 ioctls ---------- */

static int sc_querycap(struct file *file, void *priv,
		       struct v4l2_capability *cap)
{
	struct sc_dev *sc = video_drvdata(file);

	strscpy(cap->driver, SC_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Geek szitman supercamera", sizeof(cap->card));
	usb_make_path(sc->udev, cap->bus_info, sizeof(cap->bus_info));
	return 0;
}

static void sc_fill_fmt(struct v4l2_pix_format *p)
{
	p->width = SC_WIDTH;
	p->height = SC_HEIGHT;
	p->pixelformat = V4L2_PIX_FMT_MJPEG;
	p->field = V4L2_FIELD_NONE;
	p->bytesperline = 0;
	p->sizeimage = SC_IMAGE_SIZE;
	p->colorspace = V4L2_COLORSPACE_SRGB;
}

static int sc_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	sc_fill_fmt(&f->fmt.pix);
	return 0;
}

static int sc_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_MJPEG;
	f->flags = V4L2_FMT_FLAG_COMPRESSED;
	return 0;
}

static int sc_enum_framesizes(struct file *file, void *priv,
			      struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index || fsize->pixel_format != V4L2_PIX_FMT_MJPEG)
		return -EINVAL;
	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = SC_WIDTH;
	fsize->discrete.height = SC_HEIGHT;
	return 0;
}

static int sc_g_parm(struct file *file, void *priv, struct v4l2_streamparm *p)
{
	if (p->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	p->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	p->parm.capture.timeperframe.numerator = 1;
	p->parm.capture.timeperframe.denominator = 12;
	return 0;
}

static int sc_enum_input(struct file *file, void *priv, struct v4l2_input *i)
{
	if (i->index)
		return -EINVAL;
	strscpy(i->name, "Camera", sizeof(i->name));
	i->type = V4L2_INPUT_TYPE_CAMERA;
	return 0;
}

static int sc_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int sc_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static const struct v4l2_ioctl_ops sc_ioctl_ops = {
	.vidioc_querycap		= sc_querycap,
	.vidioc_enum_fmt_vid_cap	= sc_enum_fmt,
	.vidioc_g_fmt_vid_cap		= sc_fmt,
	.vidioc_s_fmt_vid_cap		= sc_fmt,
	.vidioc_try_fmt_vid_cap		= sc_fmt,
	.vidioc_enum_framesizes		= sc_enum_framesizes,
	.vidioc_g_parm			= sc_g_parm,
	.vidioc_s_parm			= sc_g_parm,
	.vidioc_enum_input		= sc_enum_input,
	.vidioc_g_input			= sc_g_input,
	.vidioc_s_input			= sc_s_input,
	.vidioc_reqbufs			= vb2_ioctl_reqbufs,
	.vidioc_create_bufs		= vb2_ioctl_create_bufs,
	.vidioc_prepare_buf		= vb2_ioctl_prepare_buf,
	.vidioc_querybuf		= vb2_ioctl_querybuf,
	.vidioc_qbuf			= vb2_ioctl_qbuf,
	.vidioc_dqbuf			= vb2_ioctl_dqbuf,
	.vidioc_expbuf			= vb2_ioctl_expbuf,
	.vidioc_streamon		= vb2_ioctl_streamon,
	.vidioc_streamoff		= vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations sc_fops = {
	.owner		= THIS_MODULE,
	.open		= v4l2_fh_open,
	.release	= vb2_fop_release,
	.read		= vb2_fop_read,
	.poll		= vb2_fop_poll,
	.mmap		= vb2_fop_mmap,
	.unlocked_ioctl	= video_ioctl2,
};

/* ---------- USB driver ---------- */

static void sc_release(struct v4l2_device *v4l2_dev)
{
	struct sc_dev *sc = container_of(v4l2_dev, struct sc_dev, v4l2_dev);

	v4l2_device_unregister(v4l2_dev);
	usb_put_dev(sc->udev);
	kfree(sc);
}

static int sc_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_interface *intf1 = usb_ifnum_to_if(udev, 1);
	struct sc_dev *sc;
	int ret;

	if (!intf1)
		return -ENODEV;

	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->udev = usb_get_dev(udev);
	sc->intf0 = intf;
	sc->intf1 = intf1;
	mutex_init(&sc->lock);
	spin_lock_init(&sc->qlock);
	INIT_LIST_HEAD(&sc->bufs);

	sc->v4l2_dev.release = sc_release;
	ret = v4l2_device_register(&intf->dev, &sc->v4l2_dev);
	if (ret) {
		usb_put_dev(udev);
		kfree(sc);
		return ret;
	}

	sc->vq.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	sc->vq.io_modes = VB2_MMAP | VB2_READ | VB2_DMABUF;
	sc->vq.drv_priv = sc;
	sc->vq.buf_struct_size = sizeof(struct sc_buf);
	sc->vq.ops = &sc_vb2_ops;
	sc->vq.mem_ops = &vb2_vmalloc_memops;
	sc->vq.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	sc->vq.min_queued_buffers = 2;
	sc->vq.lock = &sc->lock;
	sc->vq.dev = &udev->dev;
	ret = vb2_queue_init(&sc->vq);
	if (ret)
		goto err_v4l2;

	strscpy(sc->vdev.name, SC_NAME, sizeof(sc->vdev.name));
	sc->vdev.v4l2_dev = &sc->v4l2_dev;
	sc->vdev.fops = &sc_fops;
	sc->vdev.ioctl_ops = &sc_ioctl_ops;
	sc->vdev.release = video_device_release_empty;
	sc->vdev.queue = &sc->vq;
	sc->vdev.lock = &sc->lock;
	sc->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
			       V4L2_CAP_READWRITE;
	video_set_drvdata(&sc->vdev, sc);

	/* optional: report the camera button as KEY_CAMERA */
	sc->input = input_allocate_device();
	if (sc->input) {
		sc->input->name = "supercamera button";
		usb_make_path(udev, sc->phys, sizeof(sc->phys));
		sc->input->phys = sc->phys;
		sc->input->id.bustype = BUS_USB;
		sc->input->dev.parent = &intf->dev;
		input_set_capability(sc->input, EV_KEY, KEY_CAMERA);
		if (input_register_device(sc->input)) {
			input_free_device(sc->input);
			sc->input = NULL;
		}
	}

	/* the second interface carries the video endpoints */
	ret = usb_driver_claim_interface(&sc_driver, intf1, sc);
	if (ret)
		goto err_input;

	ret = video_register_device(&sc->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_claim;

	usb_set_intfdata(intf, sc);
	dev_info(&intf->dev, "supercamera registered as %s\n",
		 video_device_node_name(&sc->vdev));
	return 0;

err_claim:
	usb_driver_release_interface(&sc_driver, intf1);
err_input:
	if (sc->input)
		input_unregister_device(sc->input);
err_v4l2:
	v4l2_device_put(&sc->v4l2_dev);
	return ret;
}

static void sc_disconnect(struct usb_interface *intf)
{
	struct sc_dev *sc = usb_get_intfdata(intf);
	struct usb_interface *intf1;

	/* called for interface 1 too (claimed by us): nothing to do there */
	if (!sc || intf != sc->intf0)
		return;

	usb_set_intfdata(intf, NULL);
	vb2_video_unregister_device(&sc->vdev);	/* stops streaming */
	v4l2_device_disconnect(&sc->v4l2_dev);
	if (sc->input)
		input_unregister_device(sc->input);
	intf1 = sc->intf1;
	sc->intf1 = NULL;
	usb_driver_release_interface(&sc_driver, intf1);
	v4l2_device_put(&sc->v4l2_dev);
}

static const struct usb_device_id sc_id_table[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(0x0329, 0x2022, 0) },
	{ USB_DEVICE_INTERFACE_NUMBER(0x2ce3, 0x3828, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, sc_id_table);

static struct usb_driver sc_driver = {
	.name		= SC_NAME,
	.probe		= sc_probe,
	.disconnect	= sc_disconnect,
	.id_table	= sc_id_table,
};
module_usb_driver(sc_driver);

MODULE_DESCRIPTION("Geek szitman supercamera (USeePlus) USB endoscope V4L2 driver");
MODULE_LICENSE("GPL");
