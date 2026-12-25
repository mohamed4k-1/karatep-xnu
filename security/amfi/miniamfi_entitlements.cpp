/*
 * Entitlement queries for the AMFI stand-in (see miniamfi.c).
 *
 * The kernel asks AMFI whether a process holds an entitlement: a key in the
 * property list that is part of the program's code signature. Here the XML
 * entitlements blob is parsed into a MiniEntitlements OSObject attached to
 * the cs_blob inside miniamfi_vnode_check_signature (before 4K-to-multilevel
 * conversion can drop csb_entitlements_blob), and a copy of the raw XML blob
 * is kept so csops(CS_OPS_ENTITLEMENTS_BLOB) / SecTaskCopyValueForEntitlement()
 * return the full entitlements to iOS 13.7 daemons and frameworks.
 */

#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/OSByteOrder.h>
#include <kern/cs_blobs.h>
#include <kern/kalloc.h>
#include <mach/kern_return.h>
#include <string.h>

extern "C" {
struct proc;
struct cs_blob;
int cs_entitlements_blob_get(struct proc *p, void **out_start, size_t *out_length);
int csblob_get_entitlements(struct cs_blob *csblob, void **out_start, size_t *out_length);
void csblob_os_entitlements_set(struct cs_blob *csblob, void *entitlements);
void *csblob_os_entitlements_get(struct cs_blob *csblob);
struct cs_blob *csproc_get_blob(struct proc *p);
void loader_log_line(const char *line);
int snprintf(char *str, size_t size, const char *format, ...);

void miniamfi_attach_entitlements(struct cs_blob *csblob);
void *miniamfi_entitlements_copy_dict(const void *osent);
bool miniamfi_entitlements_copy_xml(const void *osent, CS_GenericBlob **out_blob);
kern_return_t miniamfi_entitlement_boolean_obj(const void *osent, const char *name);
kern_return_t miniamfi_entitlement_string_obj(const void *osent, const char *name, const char *value);
kern_return_t miniamfi_entitlement_object_obj(const void *osent, const char *name, void **object);
kern_return_t miniamfi_entitlement_boolean(struct proc *proc, const char *name);
kern_return_t miniamfi_entitlement_string(struct proc *proc, const char *name, const char *value);
kern_return_t miniamfi_entitlement_object(struct proc *proc, const char *name, void **object);
kern_return_t miniamfi_entitlement_present(struct proc *proc, const char *name);
}

class MiniEntitlements : public OSObject
{
	OSDeclareDefaultStructors(MiniEntitlements);

public:
	OSDictionary *dict;
	void         *xml;
	size_t        xml_len;

	virtual bool init(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(MiniEntitlements, OSObject);

bool
MiniEntitlements::init(void)
{
	return OSObject::init();
}

void
MiniEntitlements::free(void)
{
	OSSafeReleaseNULL(dict);
	if (xml != NULL && xml_len != 0) {
		kfree_data(xml, xml_len);
		xml = NULL;
		xml_len = 0;
	}
	OSObject::free();
}

static OSDictionary *
parse_xml_dict(const void *start, size_t length)
{
	size_t text_length;
	OSObject *parsed;
	OSDictionary *dict;
	char *text;

	if (start == NULL || length <= sizeof(CS_GenericBlob)) {
		return NULL;
	}
	text_length = length - sizeof(CS_GenericBlob);
	text = (char *)kalloc_data(text_length + 1, Z_WAITOK);
	if (text == NULL) {
		return NULL;
	}
	memcpy(text, ((const CS_GenericBlob *)start)->data, text_length);
	text[text_length] = '\0';
	parsed = OSUnserializeXML(text, NULL);
	kfree_data(text, text_length + 1);

	dict = OSDynamicCast(OSDictionary, parsed);
	if (dict == NULL && parsed != NULL) {
		parsed->release();
	}
	return dict;
}

static const MiniEntitlements *
as_mini(const void *osent)
{
	return OSDynamicCast(MiniEntitlements, (const OSObject *)osent);
}

void
miniamfi_attach_entitlements(struct cs_blob *csblob)
{
	void *start = NULL;
	size_t length = 0;

	if (csblob == NULL || csblob_os_entitlements_get(csblob) != NULL) {
		return;
	}
	if (csblob_get_entitlements(csblob, &start, &length) != 0 ||
	    start == NULL || length <= sizeof(CS_GenericBlob)) {
		return;
	}
	uint32_t blob_len = OSSwapBigToHostInt32(((const CS_GenericBlob *)start)->length);
	if (blob_len <= sizeof(CS_GenericBlob) || blob_len > length) {
		return;
	}
	OSDictionary *dict = parse_xml_dict(start, blob_len);
	if (dict == NULL) {
		return;
	}
	void *xml_copy = kalloc_data(blob_len, Z_WAITOK);
	if (xml_copy == NULL) {
		dict->release();
		return;
	}
	memcpy(xml_copy, start, blob_len);

	MiniEntitlements *ent = OSTypeAlloc(MiniEntitlements);
	if (ent == NULL || !ent->init()) {
		OSSafeReleaseNULL(ent);
		kfree_data(xml_copy, blob_len);
		dict->release();
		return;
	}
	ent->dict = dict;
	ent->xml = xml_copy;
	ent->xml_len = blob_len;
	csblob_os_entitlements_set(csblob, ent);
	ent->release();

	static unsigned attached_log;
	if (attached_log < 8) {
		char line[96];
		attached_log++;
		snprintf(line, sizeof(line), "miniamfi: attached %u ents (%u B)\n",
		    dict->getCount(), blob_len);
		loader_log_line(line);
	}
}

void *
miniamfi_entitlements_copy_dict(const void *osent)
{
	const MiniEntitlements *ent = as_mini(osent);
	if (ent == NULL || ent->dict == NULL) {
		return NULL;
	}
	ent->dict->retain();
	return ent->dict;
}

bool
miniamfi_entitlements_copy_xml(const void *osent, CS_GenericBlob **out_blob)
{
	const MiniEntitlements *ent = as_mini(osent);
	if (out_blob == NULL) {
		return false;
	}
	*out_blob = NULL;
	if (ent == NULL || ent->xml == NULL || ent->xml_len <= sizeof(CS_GenericBlob)) {
		return false;
	}
	void *copy = kalloc_data(ent->xml_len, Z_WAITOK);
	if (copy == NULL) {
		return false;
	}
	memcpy(copy, ent->xml, ent->xml_len);
	*out_blob = (CS_GenericBlob *)copy;
	return true;
}

static kern_return_t
dict_bool(const OSDictionary *dict, const char *name)
{
	if (dict == NULL || name == NULL) {
		return KERN_NOT_FOUND;
	}
	return dict->getObject(name) == kOSBooleanTrue ? KERN_SUCCESS : KERN_NOT_FOUND;
}

static kern_return_t
dict_string(const OSDictionary *dict, const char *name, const char *value)
{
	if (dict == NULL || name == NULL || value == NULL) {
		return KERN_NOT_FOUND;
	}
	OSObject *object = dict->getObject(name);
	OSString *string = OSDynamicCast(OSString, object);
	OSArray *array = OSDynamicCast(OSArray, object);

	if (string != NULL && string->isEqualTo(value)) {
		return KERN_SUCCESS;
	}
	for (unsigned int i = 0; array != NULL && i < array->getCount(); i++) {
		string = OSDynamicCast(OSString, array->getObject(i));
		if (string != NULL && string->isEqualTo(value)) {
			return KERN_SUCCESS;
		}
	}
	return KERN_NOT_FOUND;
}

static kern_return_t
dict_object(const OSDictionary *dict, const char *name, void **object)
{
	OSObject *value = NULL;
	if (dict != NULL && name != NULL) {
		value = dict->getObject(name);
		if (value != NULL) {
			value->retain();
		}
	}
	*object = value;
	return value != NULL ? KERN_SUCCESS : KERN_NOT_FOUND;
}

kern_return_t
miniamfi_entitlement_boolean_obj(const void *osent, const char *name)
{
	const MiniEntitlements *ent = as_mini(osent);
	return ent != NULL ? dict_bool(ent->dict, name) : KERN_NOT_FOUND;
}

kern_return_t
miniamfi_entitlement_string_obj(const void *osent, const char *name, const char *value)
{
	const MiniEntitlements *ent = as_mini(osent);
	return ent != NULL ? dict_string(ent->dict, name, value) : KERN_NOT_FOUND;
}

kern_return_t
miniamfi_entitlement_object_obj(const void *osent, const char *name, void **object)
{
	const MiniEntitlements *ent = as_mini(osent);
	if (ent == NULL) {
		*object = NULL;
		return KERN_NOT_FOUND;
	}
	return dict_object(ent->dict, name, object);
}

/* The entitlements of a process as a retained dictionary (or NULL). */
static OSDictionary *
copy_proc_entitlements(struct proc *proc)
{
	if (proc == NULL) {
		return NULL;
	}
	struct cs_blob *blob = csproc_get_blob(proc);
	if (blob != NULL) {
		const MiniEntitlements *ent = as_mini(csblob_os_entitlements_get(blob));
		if (ent != NULL && ent->dict != NULL) {
			ent->dict->retain();
			return ent->dict;
		}
	}
	void *start = NULL;
	size_t length = 0;
	if (cs_entitlements_blob_get(proc, &start, &length) != 0) {
		return NULL;
	}
	return parse_xml_dict(start, length);
}

kern_return_t
miniamfi_entitlement_boolean(struct proc *proc, const char *name)
{
	OSDictionary *dict = copy_proc_entitlements(proc);
	kern_return_t res = dict_bool(dict, name);
	OSSafeReleaseNULL(dict);
	return res;
}

kern_return_t
miniamfi_entitlement_string(struct proc *proc, const char *name, const char *value)
{
	OSDictionary *dict = copy_proc_entitlements(proc);
	kern_return_t res = dict_string(dict, name, value);
	OSSafeReleaseNULL(dict);
	return res;
}

kern_return_t
miniamfi_entitlement_object(struct proc *proc, const char *name, void **object)
{
	OSDictionary *dict = copy_proc_entitlements(proc);
	kern_return_t res = dict_object(dict, name, object);
	OSSafeReleaseNULL(dict);
	return res;
}

kern_return_t
miniamfi_entitlement_present(struct proc *proc, const char *name)
{
	OSDictionary *dict = copy_proc_entitlements(proc);
	kern_return_t res = KERN_NOT_FOUND;

	if (dict != NULL && name != NULL) {
		OSObject *value = dict->getObject(name);
		if (value != NULL && value != kOSBooleanFalse) {
			res = KERN_SUCCESS;
		}
	}
	OSSafeReleaseNULL(dict);
	return res;
}
