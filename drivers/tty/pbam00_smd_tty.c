// SPDX-License-Identifier: GPL-2.0
/* PBAM00 A.35 Bluetooth MCT transport: real TTY semantics over WCNSS RPMSG. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/rpmsg.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/mutex.h>

struct pbam00_bt_port {
	struct tty_port port;
	struct mutex lock;
	struct rpmsg_device *rpdev;
};
static struct tty_driver *pbam00_tty_driver;
static struct pbam00_bt_port pbam00_ports[2];

static int pbam00_activate(struct tty_port *port, struct tty_struct *tty)
{
	struct pbam00_bt_port *p = container_of(port, struct pbam00_bt_port, port);
	int ret;

	mutex_lock(&p->lock);
	ret = p->rpdev && p->rpdev->ept ? 0 : -ENODEV;
	mutex_unlock(&p->lock);
	return ret;
}

static const struct tty_port_operations pbam00_port_ops = {
	.activate = pbam00_activate,
};

static int pbam00_install(struct tty_driver *driver, struct tty_struct *tty)
{
	struct pbam00_bt_port *p;

	if (tty->index < 2 || tty->index > 3)
		return -ENODEV;
	p = &pbam00_ports[tty->index - 2];
	tty->driver_data = p;
	return tty_port_install(&p->port, driver, tty);
}

static int pbam00_open(struct tty_struct *tty, struct file *file)
{
	struct pbam00_bt_port *p = tty->driver_data;
	int ret;

	mutex_lock(&p->lock);
	ret = p->rpdev ? 0 : -ENODEV;
	mutex_unlock(&p->lock);
	return ret ?: tty_port_open(&p->port, tty, file);
}

static void pbam00_close(struct tty_struct *tty, struct file *file)
{
	struct pbam00_bt_port *p = tty->driver_data;

	tty_port_close(&p->port, tty, file);
}

static int pbam00_write(struct tty_struct *tty, const unsigned char *buf, int len)
{
	struct pbam00_bt_port *p = tty->driver_data;
	int ret;

	mutex_lock(&p->lock);
	ret = p->rpdev ? rpmsg_send(p->rpdev->ept, (void *)buf, len) : -ENODEV;
	mutex_unlock(&p->lock);
	return ret < 0 ? ret : len;
}

static int pbam00_write_room(struct tty_struct *tty)
{
	struct pbam00_bt_port *p = tty->driver_data;

	return READ_ONCE(p->rpdev) ? 2048 : 0;
}

static int pbam00_tiocmget(struct tty_struct *tty)
{
	struct pbam00_bt_port *p = tty->driver_data;
	u32 local, remote;
	int ret;

	mutex_lock(&p->lock);
	ret = p->rpdev ? rpmsg_get_sigs(p->rpdev->ept, &local, &remote) : -ENODEV;
	mutex_unlock(&p->lock);
	return ret < 0 ? ret : remote;
}

static int pbam00_tiocmset(struct tty_struct *tty, unsigned int set,
			 unsigned int clear)
{
	struct pbam00_bt_port *p = tty->driver_data;
	u32 local, remote;
	int ret;

	mutex_lock(&p->lock);
	ret = p->rpdev ? rpmsg_get_sigs(p->rpdev->ept, &local, &remote) : -ENODEV;
	if (!ret)
		ret = rpmsg_set_sigs(p->rpdev->ept, (local | set) & ~clear);
	mutex_unlock(&p->lock);
	return ret;
}

static const struct tty_operations pbam00_tty_ops = {
	.install = pbam00_install,
	.open = pbam00_open,
	.close = pbam00_close,
	.write = pbam00_write,
	.write_room = pbam00_write_room,
	.tiocmget = pbam00_tiocmget,
	.tiocmset = pbam00_tiocmset,
};

static int pbam00_rpmsg_probe(struct rpmsg_device *rpdev)
{
	int index = !strcmp(rpdev->id.name, "APPS_RIVA_BT_CMD") ? 3 : 2;
	struct pbam00_bt_port *p = &pbam00_ports[index - 2];
	struct device *dev;

	mutex_lock(&p->lock);
	if (p->rpdev) {
		mutex_unlock(&p->lock);
		return -EBUSY;
	}
	p->rpdev = rpdev;
	dev_set_drvdata(&rpdev->dev, p);
	mutex_unlock(&p->lock);
	dev = tty_port_register_device(&p->port, pbam00_tty_driver, index,
				       &rpdev->dev);
	if (IS_ERR(dev)) {
		mutex_lock(&p->lock);
		p->rpdev = NULL;
		mutex_unlock(&p->lock);
		return PTR_ERR(dev);
	}
	dev_info(&rpdev->dev, "PBAM00 WCNSS TTY smd%d registered\n", index);
	return 0;
}

static void pbam00_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct pbam00_bt_port *p = dev_get_drvdata(&rpdev->dev);
	int index = p - pbam00_ports + 2;

	mutex_lock(&p->lock);
	p->rpdev = NULL;
	mutex_unlock(&p->lock);
	tty_port_tty_hangup(&p->port, false);
	tty_unregister_device(pbam00_tty_driver, index);
}

static int pbam00_rpmsg_cb(struct rpmsg_device *rpdev, void *data, int len,
			 void *priv, u32 src)
{
	struct pbam00_bt_port *p = dev_get_drvdata(&rpdev->dev);
	int copied;

	if (len <= 0)
		return 0;
	copied = tty_insert_flip_string(&p->port, data, len);
	tty_flip_buffer_push(&p->port);
	if (copied != len) {
		dev_err_ratelimited(&rpdev->dev, "BT TTY RX overflow %d/%d\n", copied, len);
		return -ENOSPC;
	}
	return 0;
}

static const struct rpmsg_device_id pbam00_channels[] = {
	{ .name = "APPS_RIVA_BT_CMD" },
	{ .name = "APPS_RIVA_BT_ACL" },
	{},
};
static struct rpmsg_driver pbam00_rpmsg_driver = {
	.drv.name = "pbam00_smd_tty",
	.id_table = pbam00_channels,
	.probe = pbam00_rpmsg_probe,
	.remove = pbam00_rpmsg_remove,
	.callback = pbam00_rpmsg_cb,
};

static int __init pbam00_smd_tty_init(void)
{
	u32 project;
	int ret, i;

	if (!of_machine_is_compatible("qcom,qrd") ||
	    of_property_read_u32_index(of_root, "qcom,board-id", 2, &project) ||
	    project != 18031)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(pbam00_ports); i++) {
		tty_port_init(&pbam00_ports[i].port);
		pbam00_ports[i].port.ops = &pbam00_port_ops;
		mutex_init(&pbam00_ports[i].lock);
	}
	pbam00_tty_driver = tty_alloc_driver(4, TTY_DRIVER_REAL_RAW |
					   TTY_DRIVER_DYNAMIC_DEV);
	if (IS_ERR(pbam00_tty_driver))
		return PTR_ERR(pbam00_tty_driver);
	pbam00_tty_driver->driver_name = "pbam00_smd_tty";
	pbam00_tty_driver->name = "smd";
	pbam00_tty_driver->type = TTY_DRIVER_TYPE_SERIAL;
	pbam00_tty_driver->subtype = SERIAL_TYPE_NORMAL;
	pbam00_tty_driver->init_termios = tty_std_termios;
	pbam00_tty_driver->init_termios.c_iflag = 0;
	pbam00_tty_driver->init_termios.c_oflag = 0;
	pbam00_tty_driver->init_termios.c_lflag = 0;
	pbam00_tty_driver->init_termios.c_cflag = B115200 | CS8 | CREAD | CLOCAL;
	tty_set_operations(pbam00_tty_driver, &pbam00_tty_ops);
	ret = tty_register_driver(pbam00_tty_driver);
	if (ret)
		goto put_driver;
	ret = register_rpmsg_driver(&pbam00_rpmsg_driver);
	if (!ret)
		return 0;
	tty_unregister_driver(pbam00_tty_driver);
put_driver:
	put_tty_driver(pbam00_tty_driver);
	return ret;
}
module_init(pbam00_smd_tty_init);
MODULE_LICENSE("GPL v2");
