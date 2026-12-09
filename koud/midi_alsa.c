#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/kref.h>
#include <linux/uaccess.h>
#include <linux/usb.h>
#include <linux/mutex.h>
#include <linux/kthread.h>
#include <linux/types.h>
#include <sound/core.h>
#include <sound/rawmidi.h>
#include <sound/initval.h>

#define MIDI_INTERFACE_CLASS 1
#define MIDI_INTERFACE_SUBCLASS 3
#define MIDI_INTERFACE_PROTOCOL 0

#define MIDI_USB_EVENT_SIZE 4

#define MIDI_MAX_PORTS 16

struct midi_port
{
    struct midi_device *dev;
    struct snd_rawmidi_substream *substream;
    unsigned int endpoint_index;
    unsigned int cable_number;
	u8 jack_id;
	char name[64];
};

struct midi_in_endpoint
{
    struct midi_device *dev;
    u8 endpoint_addr;
    u16 packet_size;
    struct urb *urb;
    unsigned char *buffer;
    struct midi_port ports[MIDI_MAX_PORTS];
	u16 cable_mask;
	u16 running_mask;
	unsigned int num_ports;
	spinlock_t lock;
	bool urb_active;
};

struct midi_out_endpoint
{
    struct midi_device *dev;
    u8 endpoint_addr;
    u16 max_packet_size;
    struct urb *urb;
    unsigned char *buffer;
    dma_addr_t dma;
    struct midi_port ports[MIDI_MAX_PORTS];
	u16 cable_mask;
	u16 running_mask;
	unsigned int num_ports;
	spinlock_t lock;
    bool urb_active;
};

struct midi_device
{
	struct usb_device *udev;
	struct usb_interface *interface;
	struct snd_card *card;
	struct snd_rawmidi *rmidi;
    struct midi_in_endpoint *in_endpoints;
    unsigned int num_in_endpoints;
    struct midi_out_endpoint *out_endpoints;
    unsigned int num_out_endpoints;
	struct midi_port **input_port_map;
    unsigned int num_input_ports;
	struct midi_port **output_port_map;
    unsigned int num_output_ports;
	struct kref refCount;
	struct mutex io_mutex;
	bool disconnected;
};

static const struct usb_device_id midi_table[] = {
	{ USB_INTERFACE_INFO(MIDI_INTERFACE_CLASS, MIDI_INTERFACE_SUBCLASS, MIDI_INTERFACE_PROTOCOL) },
	{ }
};
MODULE_DEVICE_TABLE(usb, midi_table);

static void midi_delete(struct kref *refCount)
{
	struct midi_device *dev = container_of(refCount, struct midi_device, refCount);
	usb_put_intf(dev->interface);
	for (size_t i = 0; i < dev->num_in_endpoints; ++i)
	{
		struct midi_in_endpoint *ep = &dev->in_endpoints[i];
        usb_free_urb(ep->urb);
		kfree(ep->buffer);
	}
	for (size_t i = 0; i < dev->num_out_endpoints; ++i)
	{
		struct midi_out_endpoint *ep = &dev->out_endpoints[i];
		usb_free_coherent(dev->udev, ep->max_packet_size, ep->buffer, ep->dma);
        usb_free_urb(ep->urb);
	}
	kfree(dev->in_endpoints);
	kfree(dev->out_endpoints);
	kfree(dev->input_port_map);
	kfree(dev->output_port_map);
	usb_put_dev(dev->udev);
	snd_card_free(dev->card);
	kfree(dev);
}

static unsigned int midi_cin_length(unsigned int cin)
{
    switch (cin)
    {
        case 0x5:
        case 0xF: return 1;
        case 0x2:
        case 0x6:
        case 0xC:
        case 0xD: return 2;
        case 0x3:
        case 0x4:
        case 0x7:
        case 0x8:
        case 0x9:
        case 0xA:
        case 0xB:
        case 0xE: return 3;
        default: return 0;
    }
}

static void midi_bulk_in_callback(struct urb *urb)
{
    struct midi_in_endpoint *ep = urb->context;
    unsigned char *buffer = urb->transfer_buffer;
    unsigned long flags;
    bool resubmit = false;
    if (urb->status)
    {
        switch (urb->status)
        {
            case -ENOENT:
            case -ECONNRESET:
            case -ESHUTDOWN:
            case -EPERM:
                break;
            case -EPIPE:
                printk(KERN_ERR "input endpoint stalled\n");
                break;
            case -ETIME:
                printk(KERN_ERR "input urb timed out\n");
                break;
            default:
                printk(KERN_ERR "read urb finished with status %d\n", urb->status);
                break;
        }
        spin_lock_irqsave(&ep->lock, flags);
        ep->urb_active = false;
        ep->running_mask = 0;
        spin_unlock_irqrestore(&ep->lock, flags);

        return;
    }
    for (size_t i = 0; i < urb->actual_length; i += MIDI_USB_EVENT_SIZE)
    {
        unsigned char *packet = &buffer[i];
        unsigned int cable = packet[0] >> 4;
        unsigned int cin = packet[0] & 0x0F;
        unsigned int length = midi_cin_length(cin);
        struct midi_port *port;
        bool cable_running;
        if (!length || cable >= MIDI_MAX_PORTS)
            continue;
        spin_lock_irqsave(&ep->lock, flags);
        cable_running = (ep->cable_mask & (1u << cable)) && (ep->running_mask & (1u << cable));
        spin_unlock_irqrestore(&ep->lock, flags);
        if (!cable_running)
            continue;
        port = &ep->ports[cable];
        if (!port->substream)
            continue;
        snd_rawmidi_receive(port->substream, &packet[1], length);
    }
    spin_lock_irqsave(&ep->lock, flags);
    if (ep->running_mask && !READ_ONCE(ep->dev->disconnected))
        resubmit = true;
    else
        ep->urb_active = false;
    spin_unlock_irqrestore(&ep->lock, flags);
    if (resubmit)
    {
        int retval;
        retval = usb_submit_urb(urb, GFP_ATOMIC);
        if (retval < 0)
        {
            spin_lock_irqsave(&ep->lock, flags);
            ep->urb_active = false;
			ep->running_mask = 0;
            spin_unlock_irqrestore(&ep->lock, flags);
            printk(KERN_ERR "failed to resubmit input urb: %d\n", retval);
        }
    }
}

static void midi_bulk_out_callback(struct urb *urb)
{
}

static int midi_input_open(struct snd_rawmidi_substream *substream)
{
    struct midi_device *dev;
    struct midi_port *port;
	dev = substream->rmidi->private_data;
    if (substream->number >= dev->num_input_ports)
        return -ENODEV;
    port = dev->input_port_map[substream->number];
    if (!port)
        return -ENODEV;
    mutex_lock(&dev->io_mutex);
    if (dev->disconnected)
    {
        mutex_unlock(&dev->io_mutex);
        return -ENODEV;
    }
	kref_get(&dev->refCount);
    mutex_unlock(&dev->io_mutex);

    return 0;
}

static int midi_output_open(struct snd_rawmidi_substream *substream)
{
    return 0;
}

static int midi_input_close(struct snd_rawmidi_substream *substream)
{
	struct midi_device *dev;
	dev = substream->rmidi->private_data;
	kref_put(&dev->refCount, midi_delete);

    return 0;
}

static int midi_output_close(struct snd_rawmidi_substream *substream)
{
    return 0;
}

static void midi_input_trigger(struct snd_rawmidi_substream *substream, int up)
{
	struct midi_device *dev;
    struct midi_port *port;
    struct midi_in_endpoint *ep;
    unsigned long flags;
    bool submit = false;
	dev = substream->rmidi->private_data;
    if (READ_ONCE(dev->disconnected))
    	return;
	if (substream->number >= dev->num_input_ports)
        return;
    port = dev->input_port_map[substream->number];
    if (!port)
        return;
    ep = &dev->in_endpoints[port->endpoint_index];
    spin_lock_irqsave(&ep->lock, flags);
	if (READ_ONCE(dev->disconnected))
    {
        spin_unlock_irqrestore(&ep->lock, flags);
		return;
    }
    if (up)
    {
        ep->running_mask |= (1u << port->cable_number);
		if (!ep->urb_active)
        {
            ep->urb_active = true;
            submit = true;
        }
    }
    else
    {
        ep->running_mask &= ~(1u << port->cable_number);
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    if (submit)
    {
        int retval;
        retval = usb_submit_urb(ep->urb, GFP_ATOMIC);
        if (retval < 0)
        {
            spin_lock_irqsave(&ep->lock, flags);
            ep->urb_active = false;
            ep->running_mask &= ~(1u << port->cable_number);
            spin_unlock_irqrestore(&ep->lock, flags);
			printk(KERN_ERR "failed to submit input urb: %d\n", retval);
        }
    }
}

static void midi_output_trigger(struct snd_rawmidi_substream *substream, int up)
{
}

static const struct snd_rawmidi_ops midi_input_ops = {
    .open = midi_input_open,
    .close = midi_input_close,
    .trigger = midi_input_trigger,
};

static const struct snd_rawmidi_ops midi_output_ops = {
    .open = midi_output_open,
    .close = midi_output_close,
    .trigger = midi_output_trigger,
};

static int midi_parse_jacks(const unsigned char *extra, int extralen, struct midi_device *dev, unsigned int endpoint_index, bool is_in, struct midi_port *ports, u16 *cable_mask)
{
    unsigned int num_ports = 0;
    int offset = 0;
    if (!extra || extralen <= 0)
        return 0;
    while (offset < extralen)
    {
        const unsigned char *desc = extra+offset;
        unsigned int bLength;
        unsigned int num_jacks;
        if (extralen-offset < 3)
            break;
        bLength = desc[0];
        if (bLength < 3)
            break;
        if (offset+(int)bLength > extralen)
            break;
        if (desc[1] != 0x25 || desc[2] != 0x01)
        {
            offset += bLength;
            continue;
        }
        if (bLength < 4)
        {
            offset += bLength;
            continue;
        }
        num_jacks = desc[3];
        if (num_jacks > MIDI_MAX_PORTS)
    		return -EINVAL;
        if (bLength < 4+num_jacks)
        {
            offset += bLength;
            continue;
        }
        for (unsigned int cable_number = 0; cable_number < num_jacks; ++cable_number)
        {
            struct midi_port *port;
            u8 jack_id = desc[4+cable_number];
            if (*cable_mask & (1u << cable_number))
                continue;
			if (num_ports >= MIDI_MAX_PORTS)
    			return -EINVAL;
            port = &ports[num_ports];
            port->dev = dev;
            port->endpoint_index = endpoint_index;
            port->cable_number = cable_number;
            port->substream = NULL;
            snprintf(port->name, sizeof(port->name), "MIDI %s %u", is_in ? "IN" : "OUT", cable_number);
            port->jack_id = jack_id;
            *cable_mask |= (1u << cable_number);
            num_ports++;
        }
        offset += bLength;
    }

    return (int)num_ports;
}

static struct snd_rawmidi_substream *midi_get_substream(struct snd_rawmidi *rmidi, int direction, unsigned int number)
{
    struct snd_rawmidi_substream *substream;
    list_for_each_entry(substream, &rmidi->streams[direction].substreams, list)
    {
        if (substream->number == number)
            return substream;
    }

    return NULL;
}

static int midi_probe(struct usb_interface *interface, const struct usb_device_id *id)
{
	struct midi_device *dev;
	struct usb_host_interface *altsetting;
	unsigned int num_endpoints;
	int retval;
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	kref_init(&dev->refCount);
	mutex_init(&dev->io_mutex);
	dev->udev = usb_get_dev(interface_to_usbdev(interface));
	dev->interface = usb_get_intf(interface);
	altsetting = interface->cur_altsetting;
	num_endpoints = altsetting->desc.bNumEndpoints;
	if (num_endpoints)
	{
		dev->in_endpoints = kcalloc(num_endpoints, sizeof(*dev->in_endpoints), GFP_KERNEL);
		dev->out_endpoints = kcalloc(num_endpoints, sizeof(*dev->out_endpoints), GFP_KERNEL);
		if (!dev->in_endpoints || !dev->out_endpoints)
		{
			retval = -ENOMEM;
			goto error;
		}
	}
	retval = snd_card_new(&dev->interface->dev, -1, NULL, THIS_MODULE, 0, &dev->card);
	if (retval < 0)
		goto error;
	for (size_t i = 0; i < num_endpoints; ++i)
	{
		struct usb_host_endpoint *host_ep = &altsetting->endpoint[i];
		if (((host_ep->desc.bmAttributes & 0x03) == 0x02) && (host_ep->desc.bEndpointAddress & 0x80))
		{
			struct midi_in_endpoint *ep = &dev->in_endpoints[dev->num_in_endpoints++];
			int num_ports;
			ep->dev = dev;
			ep->endpoint_addr = host_ep->desc.bEndpointAddress;
			ep->packet_size = le16_to_cpu(host_ep->desc.wMaxPacketSize);
			ep->urb = usb_alloc_urb(0, GFP_KERNEL);
			if (!ep->urb)
			{
				retval = -ENOMEM;
				goto error;
			}
			ep->buffer = kmalloc(ep->packet_size, GFP_KERNEL);
			if (!ep->buffer)
			{
				retval = -ENOMEM;
				goto error;
			}
			usb_fill_bulk_urb(ep->urb, dev->udev, usb_rcvbulkpipe(dev->udev, ep->endpoint_addr), ep->buffer, ep->packet_size, midi_bulk_in_callback, ep);
			num_ports = midi_parse_jacks(host_ep->extra, host_ep->extralen, dev, dev->num_in_endpoints-1, true, ep->ports, &ep->cable_mask);
			if (num_ports < 0)
			{
				retval = num_ports;
				goto error;
			}
			ep->num_ports = (unsigned int)num_ports;
			dev->num_input_ports += ep->num_ports;
			spin_lock_init(&ep->lock);
		}
		if (((host_ep->desc.bmAttributes & 0x03) == 0x02) && !(host_ep->desc.bEndpointAddress & 0x80))
		{
			struct midi_out_endpoint *ep = &dev->out_endpoints[dev->num_out_endpoints++];
			int num_ports;
			ep->dev = dev;
			ep->endpoint_addr = host_ep->desc.bEndpointAddress;
			ep->max_packet_size = le16_to_cpu(host_ep->desc.wMaxPacketSize);
			ep->urb = usb_alloc_urb(0, GFP_KERNEL);
			if (!ep->urb)
			{
				retval = -ENOMEM;
				goto error;
			}
			ep->buffer = usb_alloc_coherent(dev->udev, ep->max_packet_size, GFP_KERNEL, &ep->dma);
			if (!ep->buffer)
			{
				retval = -ENOMEM;
				goto error;
			}
			ep->urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
			ep->urb->transfer_dma = ep->dma;
			num_ports = midi_parse_jacks(host_ep->extra, host_ep->extralen, dev, dev->num_out_endpoints-1, false, ep->ports, &ep->cable_mask);
			if (num_ports < 0)
			{
				retval = num_ports;
				goto error;
			}
			ep->num_ports = (unsigned int)num_ports;
			dev->num_output_ports += ep->num_ports;
			spin_lock_init(&ep->lock);
		}
	}
	if (!dev->num_in_endpoints && !dev->num_out_endpoints)
	{
		retval = -ENODEV;
		goto error;
	}
	if (!dev->num_input_ports && !dev->num_output_ports)
    {
        retval = -ENODEV;
        goto error;
    }
	retval = snd_rawmidi_new(dev->card, NULL, 0, dev->num_output_ports, dev->num_input_ports, &dev->rmidi);
	if (retval < 0)
		goto error;
	dev->rmidi->private_data = dev;
	dev->rmidi->info_flags = 0;
	if (dev->num_input_ports)
		dev->rmidi->info_flags |= SNDRV_RAWMIDI_INFO_INPUT;
	if (dev->num_output_ports)
		dev->rmidi->info_flags |= SNDRV_RAWMIDI_INFO_OUTPUT;
	if (dev->num_input_ports && dev->num_output_ports)
		dev->rmidi->info_flags |= SNDRV_RAWMIDI_INFO_DUPLEX;
	snd_rawmidi_set_ops(dev->rmidi, SNDRV_RAWMIDI_STREAM_INPUT, &midi_input_ops);
	snd_rawmidi_set_ops(dev->rmidi, SNDRV_RAWMIDI_STREAM_OUTPUT, &midi_output_ops);
	if (dev->num_input_ports)
	{
		dev->input_port_map = kcalloc(dev->num_input_ports, sizeof(*dev->input_port_map), GFP_KERNEL);
		if (!dev->input_port_map)
		{
			retval = -ENOMEM;
			goto error;
		}
	}
	if (dev->num_output_ports)
	{
		dev->output_port_map = kcalloc(dev->num_output_ports, sizeof(*dev->output_port_map), GFP_KERNEL);
		if (!dev->output_port_map)
		{
			retval = -ENOMEM;
			goto error;
		}
	}
	unsigned int port_index = 0;
	for (size_t i = 0; i < dev->num_in_endpoints; ++i)
	{
		struct midi_in_endpoint *ep = &dev->in_endpoints[i];
		for (size_t j = 0; j < ep->num_ports; ++j)
		{
			ep->ports[j].substream = midi_get_substream(dev->rmidi, SNDRV_RAWMIDI_STREAM_INPUT, port_index);
			if (!ep->ports[j].substream)
			{
				retval = -EINVAL;
				goto error;
			}
			dev->input_port_map[port_index] = &ep->ports[j];
        	port_index++;
		}	
	}
	port_index = 0;
	for (size_t i = 0; i < dev->num_out_endpoints; ++i)
	{
		struct midi_out_endpoint *ep = &dev->out_endpoints[i];
		for (size_t j = 0; j < ep->num_ports; ++j)
		{
			ep->ports[j].substream = midi_get_substream(dev->rmidi, SNDRV_RAWMIDI_STREAM_OUTPUT, port_index);
			if (!ep->ports[j].substream)
			{
				retval = -EINVAL;
				goto error;
			}
			dev->output_port_map[port_index] = &ep->ports[j];
        	port_index++;
		}
	}
	retval = snd_card_register(dev->card);
	if (retval < 0)
		goto error;
	usb_set_intfdata(interface, dev);
	printk(KERN_DEBUG "Device connected: %s %s (%u in ep, %u out ep, %u in ports, %u out ports)\n", dev->udev->manufacturer, dev->udev->product, dev->num_in_endpoints, dev->num_out_endpoints, dev->num_input_ports, dev->num_output_ports);
	
	return 0;

error:
	kref_put(&dev->refCount, midi_delete);

	return retval;
}

static void midi_disconnect(struct usb_interface *interface)
{
	struct midi_device *dev;
	dev = usb_get_intfdata(interface);
	mutex_lock(&dev->io_mutex);
	dev->disconnected = true;
	mutex_unlock(&dev->io_mutex);
	snd_card_disconnect(dev->card);
	for (size_t i = 0; i < dev->num_in_endpoints; ++i)
    {
        struct midi_in_endpoint *ep = &dev->in_endpoints[i];
		unsigned long flags;
		spin_lock_irqsave(&ep->lock, flags);
        ep->running_mask = 0;
		spin_unlock_irqrestore(&ep->lock, flags);
        usb_poison_urb(ep->urb);
        spin_lock_irqsave(&ep->lock, flags);
        ep->urb_active = false;
        spin_unlock_irqrestore(&ep->lock, flags);
    }
    for (size_t i = 0; i < dev->num_out_endpoints; ++i)
    {
        struct midi_out_endpoint *ep = &dev->out_endpoints[i];
		unsigned long flags;
        spin_lock_irqsave(&ep->lock, flags);
		ep->running_mask = 0;
		spin_unlock_irqrestore(&ep->lock, flags);
        usb_poison_urb(ep->urb);
        spin_lock_irqsave(&ep->lock, flags);
        ep->urb_active = false;
        spin_unlock_irqrestore(&ep->lock, flags);
   	}
	printk(KERN_DEBUG "Device disconnected: %s %s\n", dev->udev->manufacturer, dev->udev->product);
	kref_put(&dev->refCount, midi_delete);
}

static struct usb_driver midi_driver = {
	.name =	"midi_alsa",
	.id_table =	midi_table,
	.probe = midi_probe,
	.disconnect = midi_disconnect,
};

module_usb_driver(midi_driver);

MODULE_LICENSE("GPL v2");